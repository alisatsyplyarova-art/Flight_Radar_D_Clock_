// Flight Radar-D & Clock
// GitHub: https://github.com/alisatsyplyarova-art/flight-radar-d-clock

#ifndef ARDUINO_USB_CDC_ON_BOOT
#define ARDUINO_USB_CDC_ON_BOOT 1
#endif

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <esp_mac.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <LovyanGFX.hpp>
#include <math.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <sys/time.h>
#include <esp_sntp.h>
#include <esp_system.h>
#include <esp_random.h>
#include <esp_heap_caps.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/base64.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include "config.h"
#include "fr24_web_source.h"
#include "radar_map_data.h"
#include "radar_airports_data.h"

#define FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION "2.1.27"

#if FIRMWARE_MAC_PROTECTION == 1
bool firmwareLicenseRestricted = false;

bool firmwareMacAuthorized() {
  uint8_t mac[6] = {};
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) return false;

  char actualMac[18] = {};
  snprintf(actualMac, sizeof(actualMac), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

  for (size_t i = 0; i < 17; ++i) {
    if (toupper((unsigned char)actualMac[i]) !=
        toupper((unsigned char)FIRMWARE_LICENSED_MAC[i])) return false;
  }
  return FIRMWARE_LICENSED_MAC[17] == '\0';
}
#else
bool firmwareLicenseRestricted = false;
#endif

// Получение аппаратного STA MAC напрямую из eFuse; не зависит от запуска Wi-Fi-драйвера.
String hardwareStaMacString() {
  uint8_t mac[6] = {};
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) return "unavailable";
  bool allZero = true;
  for (size_t i = 0; i < sizeof(mac); ++i) {
    if (mac[i] != 0) { allZero = false; break; }
  }
  if (allZero) return "unavailable";
  char value[18] = {};
  snprintf(value, sizeof(value), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(value);
}

// Статические надписи (город, масштаб, счётчик) перерисовываются только при изменении.
// true — экран был закрашен целиком, надписи нужно нарисовать заново.
bool staticDirty = true;
constexpr int DYN_Y0 = 0;           // самолёты могут заходить под верхние и нижние надписи
constexpr int DYN_H  = SCREEN_H;  // полная высота круглого дисплея 240×240

// Тип объявлен в начале файла: Arduino IDE вставляет прототипы функций выше их кода.
// Борт из любого источника. source: 'O' — OpenSky, 'A' — adsb.fi, 'P' — airplanes.live,
// 'L' — adsb.lol, 'N' — adsb.one, 'F' — Flightradar24, 'V' — FlyItalyADSB, 'S' — FR24 Standard API, 'W' — FR24 Live Feed.
struct Aircraft {
  char icao[7];
  char callsign[10];
  char registration[16] = "";
  char source;
  double lat;
  double lon;
  double altitudeM;
  double track;
  double speedMps = -1.0;   // по умолчанию скорость неизвестна (проверка до заполнения поля не должна скрывать борт)
  double verticalSpeedMps;       // скорость набора/снижения, м/с; NAN — нет данных
  double distanceKm;
  double ageS;               // возраст позиции при получении, секунды
  bool positionAgeKnown = false;
  unsigned long positionAt;  // millis(), соответствующий моменту позиции
  unsigned long reportedAt = 0; // millis() последнего ответа источника с этим бортом (для удержания между опросами)
  char squawk[5] = "";       // код ответчика (4 цифры); пусто — неизвестен
  char fr24Id[20] = "";      // внутренний ID FR24 Standard API; ICAO из него не выводится
  bool onGround = false;
  bool onGroundKnown = false;
  bool trackKnown = false;
  char aircraftType[8] = ""; // короткий код типа, если источник его передал
  char airlineName[48] = "";
  char originName[56] = "";
  char destinationName[56] = "";
  char originCode[8] = "";
  char destinationCode[8] = "";
  char flightNumber[16] = "";
  char flightStatus[48] = "";
};
bool aircraftIsSelected(const Aircraft& a);
bool aircraftHiddenByGroundFilter(const Aircraft& a);

// Объявления нужны веб-обработчикам, которые расположены выше основного блока радара.
extern Aircraft aircraft[MAX_AIRCRAFT];
extern int aircraftCount;
extern bool haveSuccessfulData;
extern unsigned long lastFetchOkAt;

// Состояние паузы после ошибок источника.
struct SourceState {
  unsigned long pauseUntil;  // пауза после ошибки
  unsigned long pauseMs;
  unsigned long nextAt;      // когда источник опрашивать в следующий раз
};

// Состояние тестового источника объявлено до веб-обработчиков, использующих его.
SourceState srcFr24RestTest = {0, 0, 0};
SourceState srcFr24Web = {0, 0, 0};

// Параметры кадра приборных циферблатов, которые рисуются полосами через спрайт.
struct FaceCtx {
  int kind;       // 0 — авиагоризонт, 1 — высотомер, 2 — хронограф
  bool timeOk;    // время известно
  int hh, mm, ss, wday, mday, mon;
  int ohh, omm, oss;   // предыдущее время (для прокрутки цифр высотомера)
  float animP;         // фаза прокрутки цифр: 0 — старые, 1 — новые
  float secFrac;       // доля текущей секунды (для ленты секунд)
  uint32_t ms;         // millis() кадра (для прокрутки рельефа и мигания)
  float bank, pitch;
  float heading;       // курс для гирокомпаса, градусы
  bool wxOk;           // погода получена
  float wdir, wspd;    // ветер: откуда дует (градусы), скорость км/ч
  float oat, qnh;      // температура наружного воздуха °C, давление у уровня моря гПа
  int wxCode;          // условный код погоды
  float hum, precip, cloud;   // влажность %, осадки мм, облачность %
};

// ============================================================
// Flight Radar-D & Clock
// ESP32-C3 Mini + GC9A01 240x240
// LovyanGFX 1.2.34, ArduinoJson 7.x
// ============================================================

// GC9A01: настройки выводов для ESP32-C3 Mini
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_GC9A01 _panel;
  lgfx::Bus_SPI _bus;

public:
  LGFX() {
    {
      auto cfg = _bus.config();

      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = true;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;

      cfg.pin_sclk = TFT_SCLK;
      cfg.pin_mosi = TFT_MOSI;
      cfg.pin_miso = TFT_MISO;
      cfg.pin_dc = TFT_DC;

      _bus.config(cfg);
      _panel.setBus(&_bus);
    }

    {
      auto cfg = _panel.config();

      cfg.pin_cs = TFT_CS;
      cfg.pin_rst = TFT_RST;
      cfg.pin_busy = -1;

      cfg.panel_width = 240;
      cfg.panel_height = 240;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits = 1;
      cfg.readable = false;
      cfg.invert = true;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;

      _panel.config(cfg);
    }

    setPanel(&_panel);
  }
};

LGFX tft;
// ---------- Цвета RGB565 ----------
constexpr uint16_t C_BG      = 0x0000;
constexpr uint16_t C_GREEN   = 0x07E0;
constexpr uint16_t C_DARKGRN = 0x0200;
constexpr uint16_t C_CYAN    = 0x07FF;
constexpr uint16_t C_GRAY    = 0x8410;
constexpr uint16_t C_YELLOW  = 0xFFE0;
constexpr uint16_t C_WHITE   = 0xFFFF;
constexpr uint16_t C_RED     = 0xF800;
constexpr uint16_t C_ORANGE  = 0xFD20;
constexpr uint16_t C_LAVENDER = 0xB9BF;
constexpr uint16_t C_BLUE = 0x551F;   // небесно-синий ≈ RGB(80, 160, 255), читается на чёрном фоне
constexpr uint16_t C_MAP_BLUE = 0x01F0;  // тёмно-синий ≈ RGB(0, 60, 128): контуры карты под радаром
constexpr uint16_t C_SCALE_GREEN = 0x0320; // масштаб: светлее тёмно-зелёного (0x0200), но темнее цвета аэропорта (C_GREEN)

int radiusIndex = RADAR_DEFAULT_RADIUS_INDEX;
int cfgUnits = 0;         // 0 — километры, 1 — мили (только подписи)
int cfgCustomRangeKm = 0; // свой масштаб в км; 0 — не задан, используется список
int cfgLang = 0;          // язык веб-страницы и экрана настройки: 0 — русский, 1 — английский
int cfgTzMin = 420;      // часовой пояс в минутах от UTC (по умолчанию +7)
bool cfgAutoSync = true; // время и пояс брать из браузера
volatile bool clockTimeSynced = false; // подтверждена синхронизация NTP или браузером
String cfgNtpServer = "pool.ntp.org"; // основной сервер времени NTP
int cfgStartMode = 0;    // что показывать при запуске: 0 — радар, 1 — часы
int cfgClockStyle = 1;   // Внутренние индексы стилей 0..7
bool cfgHorizonMotion = true; // Симуляция движения авиагоризонта
bool cfgGyroMotion = true;    // Симуляция вращения гирокомпаса
const int CLOCK_STYLE_COUNT = 14;   // число стилей часов
uint16_t cfgClockMask = 0x3FFF;     // по умолчанию включены все стили
bool cfgClockAuto = false;
bool cfgNightOffClock = false; // ночью выключать экран в режиме часов
bool cfgNightOffRadar = false; // ночью выключать экран в режиме радара
int cfgNightStartMin = 1320;   // начало ночи, минут от полуночи (22:00)
int cfgDayStartMin = 420;      // начало дня, минут от полуночи (07:00)
bool screenSleeping = false;   // панель сейчас в спящем режиме
bool nightWakeActive = false;  // экран включён нажатием кнопки ночью на 15 с
unsigned long nightWakeUntil = 0;
// показывать выбранные стили по кругу
int cfgClockDur[CLOCK_STYLE_COUNT] = {30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30};   // секунд на стиль
unsigned long clockStyleSince = 0;  // когда включён текущий стиль (для показа по кругу)
bool clockAutoActive = false;       // показ по кругу сейчас работает
bool autoSelectPending = false;     // при листании выбран пункт «АВТО», ждём подтверждения
unsigned long autoSelectAt = 0;     // когда выбран пункт «АВТО»
const unsigned long AUTO_SELECT_MS = 2500;   // сколько ждать подтверждения
const unsigned long AIRPORT_SELECT_MS = 4000; // пункты «Случайный» и «Домашний»: дольше, чтобы успеть прочитать
// Стили, которые целиком рисуются кадрами через спрайт: высотомер, хронограф, ILS, транспондер, TERRAIN.
inline bool isFaceStyle(int s) { return s == 4 || s == 5 || s == 6 || s >= 8; }
// Стили погоды: ветер и метео, данные Open-Meteo.
inline bool isWeatherStyle(int s) { return s == 11 || s == 12 || s == 13; }
bool cfgOpenSkyEnabled = false;
bool cfgAdsbFiEnabled = true;
unsigned long cfgAdsbFiIntervalMs = 10000;
bool cfgAirplanesEnabled = false;
unsigned long cfgAirplanesIntervalMs = 10000;
bool cfgAdsbLolEnabled = false;                 // adsb.lol — бесплатно, без ключа
unsigned long cfgAdsbLolIntervalMs = 12000;
bool cfgAdsbOneEnabled = false;                // adsb.one — бесплатно, без ключа
unsigned long cfgAdsbOneIntervalMs = 10000;
bool cfgFr24Enabled = false;                   // Flightradar24 — официальный API, нужен токен (платный)
unsigned long cfgFr24IntervalMs = 60000;
String cfgFr24Token;
bool cfgFr24sEnabled = false;                   // FR24 Standard API: локальный сервер, без токена
bool cfgFr24RestTestEnabled = false;              // fr24-rest-Test: отдельный тестовый источник, выключен по умолчанию
unsigned long cfgFr24RestTestIntervalMs = 30000;
bool cfgFr24WebEnabled = false;
unsigned long cfgFr24WebIntervalMs = 120000;
String cfgFr24sHost = "";   // адрес локального сервера FR24 Standard задаётся на странице «Источники»; пусто — источник не запрашивается
int cfgFr24sPort = 8765;
bool cfgFr24sPrimaryEnabled = true;
String cfgFr24sHost2 = "";
int cfgFr24sPort2 = 8765;
bool cfgFr24sEnabled2 = false;
String cfgFr24sHost3 = "";
int cfgFr24sPort3 = 8765;
bool cfgFr24sEnabled3 = false;
unsigned long cfgFr24sIntervalMs = FR24_STANDARD_DEFAULT_INTERVAL_MS;
bool cfgFlyItalyEnabled = false;               // FlyItalyADSB — бесплатный ключ, радиус до 500 км
String cfgFlyItalyKey;                         // ключ FlyItalyADSB (заголовок X-Api-Key)
String cfgStadiaKey;                           // ключ Stadia Maps (карта на странице /aircraft)

// Явные объявления: функции используются выше по тексту (страница сети, API самолётов).
// Без них сборка Arduino IDE может не увидеть их (ошибка "was not declared in this scope").
String deviceSerial();
String sanitizeMdnsSuffix(const String& raw);
String loadMdnsSuffix();
String mdnsHostName();
double distanceKm(double lat1, double lon1, double lat2, double lon2);
void predictedPosition(double aircraftLat, double aircraftLon, double speedMps, double track,
                       unsigned long positionAt, double &lat, double &lon);
bool aircraftFresh(const Aircraft& a);
constexpr unsigned long FLYITALY_INTERVAL_MS = 30000;  // бесплатный план: 30 запросов в минуту на ключ
constexpr int FLYITALY_MAX_KM = 500;           // радиус бесплатного плана
// Что выводить рядом с самолётом: биты 1 — позывной, 2 — высота, 4 — скорость,
// 8 — курс, 16 — расстояние, 32 — ICAO.
int cfgLabelMask = 0x45; // по умолчанию: позывной (1), скорость (4), маршрут (64). Биты: 1 позывной, 2 высота, 4 скорость, 8 курс, 16 расстояние, 32 ICAO, 64 маршрут (вылет > прилёт)
bool cfgShowAircraftType = true;  // тип самолёта показан по умолчанию
bool cfgShowFlightNumber = false; // номер рейса выключен по умолчанию
bool cfgShowRegistration = false;
bool cfgShowGroundLabel = false;
bool cfgShowAgeLabel = false;
int cfgLabelUnits = 0;   // 0 — метрические (км, км/ч), 1 — авиационные (FL, kt, nm)
int cfgLabelFont = 1;    // размер шрифта подписей возле самолётов: 1 — мелкий, 2 — средний, 4 — крупный
int cfgAircraftIcon = 0; // вид значка: 0 — жёлтый силуэт самолёта, 1 — красный треугольник
int cfgAircraftIconSize = 2; // размер значка: 1 — маленький, 2 — средний, 3 — крупный
bool cfgTrackSelected = false;  // отслеживать только выбранный самолёт: на радаре нет других, масштаб растёт, пока он на экране
bool cfgHideGroundAircraft = false; // фильтр только по явному on_ground=true
int cfgMaxLabels = 5;          // сколько подписей с позывными рисовать (1–MAX_LABELS)
int cfgHideSpeedBelowKmh = 150;  // борта со скоростью не выше этого значения (км/ч) скрыты; 0 — только стоящие
bool trackingHides(const char* icao);
bool trackingHidesAircraft(const Aircraft& a);
bool trackedAircraftVisible();
String cfgSelectedAircraftIcao = ""; // ICAO борта, выделенного на дисплее; пустая строка — не выбран
// Выбор борта: по ICAO, а если ICAO нет (FR24 Standard API) — по fr24Id.
bool selectionIdValid(const String& id) {
  if (id.length() == 0 || id.length() > 19) return false;
  for (size_t k = 0; k < id.length(); ++k) {
    const char ch = id[k];
    if (!(isalnum((unsigned char)ch) || ch == '-' || ch == '_')) return false;
  }
  return true;
}
bool aircraftIsSelected(const Aircraft& a) {
  if (cfgSelectedAircraftIcao.length() == 0) return false;
  if (a.icao[0] && strcmp(a.icao, cfgSelectedAircraftIcao.c_str()) == 0) return true;
  return a.fr24Id[0] && strcmp(a.fr24Id, cfgSelectedAircraftIcao.c_str()) == 0;
}
bool cfgTrailsEnabled = false; // следы самолётов выключены по умолчанию (экономия памяти)
bool cfgMapEnabled = RADAR_MAP_ENABLED; // карта границ, рек и озёр под радаром (включается на главной странице)
bool cfgAirportsEnabled = true;   // крупные аэропорты мира: точка и IATA-код (галочка на странице «Источники данных»)
constexpr int AIRPORT_LABEL_MAX_KM = 200; // коды аэропортов показываются при масштабе не больше этого
constexpr int WX_PROVIDER_COUNT = 4;   // число провайдеров погоды
int cfgWxProvider = 3;              // источник погоды: 0 Open-Meteo, 1 OpenWeatherMap, 2 WeatherStack, 3 NOAA METAR (аэропорт)
String cfgWxKeyOwm, cfgWxKeyWs;      // ключи API (хранятся в Preferences, в резервную копию не попадают)
bool cfgWxFahrenheit = false;        // температура в °F (по умолчанию °C)
bool cfgWxMmHg = false;             // давление в мм рт. ст. (по умолчанию гПа)
bool cfgIlsMove = true;              // движение глиссады (ILS) в симуляции приборов
bool cfgTerrainMove = true;          // движение рельефа (TERRAIN) в симуляции приборов
int cfgTrailDurationSec = 120; // длина следа: 30, 60 или 120 секунд
// Листание масштабов радара кнопкой (дополнительная функция).
bool cfgScalePaging = true;                   // короткое нажатие в радаре листает масштабы
uint16_t cfgScaleMask = (1U << RADII_COUNT) - 1;   // какие масштабы в списке
bool cfgScaleAuto = false;                    // показывать отмеченные масштабы по кругу
int cfgScaleDur[RADII_COUNT];                 // секунд на каждый масштаб при показе по кругу
bool scaleAutoActive = false;                 // показ масштабов по кругу сейчас работает
bool scaleSelectPending = false;              // выбран пункт «АВТО», ждём подтверждения
unsigned long scaleSelectAt = 0;
bool randomSelectPending = false;           // выбран пункт «Случайный аэропорт», ждём подтверждения
unsigned long randomSelectAt = 0;
bool airportPickIsHome = false;             // подтверждаемый пункт — «Домашний аэропорт» (иначе — «Случайный»)
bool randomPaused = false;                  // выбран домашний аэропорт: случайная смена остановлена до нового выбора
bool inRandomAirport = false;               // сейчас работает случайный аэропорт
bool pendingScreenDirty = false;            // экран пункта листания нужно нарисовать, когда кнопку перестали нажимать
unsigned long pendingScreenAt = 0;
int lastPagerSlot = -1;                     // последний пункт листания кнопкой: масштаб, АВТО (RADII_COUNT), случайный (+1) или домашний (+2)
int preRandomRadiusIndex = -1;              // масштаб до первого перехода на случайный аэропорт
double homeCenterLat = 0.0, homeCenterLon = 0.0;   // аэропорт с главной страницы
String homeCity, homeAirportCode;
unsigned long scaleSince = 0;                 // когда включён текущий масштаб
// Автопоиск самолётов: нет самолётов заданное время — переходим на следующий масштаб (до 400 км).
bool cfgSearchEnabled = false;
int cfgSearchMin = 1;                         // сколько минут ждать на каждом масштабе
unsigned long searchEmptySince = 0;           // с какого момента на экране пусто
const int SEARCH_MAX_KM = 400;

// Автомасштаб по числу самолётов и случайный аэропорт (настройки на странице «Масштабы»).
bool cfgCountScaleOn = true;        // менять масштаб по числу самолётов (вместо автопоиска)
int cfgCountMax = 15;               // самолётов больше этого числа — масштаб уменьшается
bool cfgRandomAptOn = false;         // раз в N минут центр радара переходит на случайный аэропорт
int cfgRandomAptMin = 10;           // интервал случайного аэропорта, минут
constexpr unsigned long COUNT_SCALE_EMPTY_MS = 60000UL;     // самолётов нет столько — масштаб увеличивается
constexpr unsigned long COUNT_SCALE_COOLDOWN_MS = 15000UL;  // пауза между шагами автомасштаба
unsigned long countScaleEmptySince = 0;
unsigned long countScaleStepAt = 0;
unsigned long randomAptNextAt = 0;  // когда следующий случайный аэропорт, millis (0 — ещё не запланирован)
bool clockMode = false;  // false — радар, true — часы (удержание BOOT 3 с)

// Текст на нужном языке (русский по умолчанию).
// Встроенный резервный пароль точки доступа: используется, если в config.h пароль отсутствует/пустой/некорректный.
static const char* effectiveRadarApPassword() {
  const char* configured = RADAR_AP_PASSWORD;
  return (configured != nullptr && strlen(configured) >= 8) ? configured : "11223344";
}

String tr(const char* ru, const char* en) {
  return cfgLang == 1 ? String(en) : String(ru);
}

// NTP callback: synchronization is accepted only after a real SNTP response.
void onNtpTimeSync(struct timeval* tv) {
  (void)tv;
  clockTimeSynced = true;
}

// Apply fixed local timezone even when Wi-Fi is unavailable. POSIX TZ signs are reversed.
void applyLocalTimezone() {
  const int off = cfgTzMin;
  const int absMin = (off >= 0) ? off : -off;
  const char sign = (off >= 0) ? '-' : '+'; // UTC+4 -> UTC-4
  char tz[24];
  if ((absMin % 60) == 0) snprintf(tz, sizeof(tz), "UTC%c%d", sign, absMin / 60);
  else snprintf(tz, sizeof(tz), "UTC%c%d:%02d", sign, absMin / 60, absMin % 60);
  setenv("TZ", tz, 1);
  tzset();
}

// Индекс RADII_COUNT означает «свой масштаб».
int currentRangeKm() {
  if (radiusIndex >= RADII_COUNT) return cfgCustomRangeKm;
  return RADII_KM[radiusIndex];
}

// Подпись масштаба в выбранных единицах. Внутри всё считается в км.
String rangeText(int km) {
  if (cfgUnits == 0) return String(km) + "km";
  double mi = km / 1.609344;
  if (mi < 10) return String(mi, 1) + "mi";
  return String((int)lround(mi)) + "mi";
}

// Основные международные аэропорты столиц и крупных столичных агломераций.
// Координаты — аэропортов, а не географический центр города.
struct CapitalAirport {
  const char* city;      // русское название
  const char* airport;   // русское название аэропорта
  double lat;
  double lon;
  const char* cityEn;    // английское название
  const char* airportEn;
};

const CapitalAirport CAPITAL_AIRPORTS[] = {
  // Нумерация: 1–125 — российские аэропорты по алфавиту, 126–189 — иностранные (включая Кыргызстан) по алфавиту.
  {"Абакан", "Абакан (ABA)", 53.7400, 91.3850, "Abakan", "Abakan (ABA)"},  // 1
  {"Амдерма", "Амдерма (AMV)", 69.7637, 61.5567, "Amderma", "Amderma (AMV)"},  // 2
  {"Анадырь", "Анадырь (DYR)", 64.7349, 177.7410, "Anadyr", "Ugolny Yuri Ryktheu (DYR)"},  // 3
  {"Архангельск", "Архангельск (ARH)", 64.6003, 40.7167, "Arkhangelsk", "Talagi (ARH)"},  // 4
  {"Астрахань", "Нариманово (ASF)", 46.2828, 48.0105, "Astrakhan", "Astrakhan Narimanovo Boris M. Kustodiev (ASF)"},  // 5
  {"Балаково", "Балаково (BWO)", 51.8583, 47.7456, "Balakovo", "Balakovo (BWO)"},  // 6
  {"Барнаул", "Барнаул (BAX)", 53.3613, 83.5397, "Barnaul", "Barnaul Gherman Titov (BAX)"},  // 7
  {"Белоярский", "Белоярский (EYK)", 63.6869, 66.6986, "Beloyarskiy", "Beloyarskiy (EYK)"},  // 8
  {"Благовещенск", "Благовещенск (BQS)", 50.4267, 127.4155, "Blagoveshchensk", "Ignatyevo (BQS)"},  // 9
  {"Бованенково", "Бованенково (BVJ)", 70.3153, 68.3336, "Bovanenkovo", "Bovanenkovo (BVJ)"},  // 10
  {"Братск", "Братск (BTK)", 56.3696, 101.7018, "Bratsk", "Bratsk (BTK)"},  // 11
  {"Бугульма", "Бугульма (UUA)", 54.6412, 52.8002, "Bugulma", "Bugulma (UUA)"},  // 12
  {"Ванавара", "Ванавара (VAQ)", 60.3562, 102.3096, "Vanavara", "Vanavara (VAQ)"},  // 13
  {"Великий Устюг", "Великий Устюг (VUS)", 60.7883, 46.2600, "Veliky Ustyug", "Velikiy Ustyug (VUS)"},  // 14
  {"Вилюйск", "Вилюйск (VYI)", 63.7567, 121.6933, "Vilyuysk", "Vilyuisk (VYI)"},  // 15
  {"Владивосток", "Кневичи (VVO)", 43.3963, 132.1482, "Vladivostok", "Vladivostok (VVO)"},  // 16
  {"Владикавказ", "Беслан (OGZ)", 43.2051, 44.6066, "Vladikavkaz", "Vladikavkaz Beslan (OGZ)"},  // 17
  {"Волгоград", "Гумрак (VOG)", 48.7813, 44.3392, "Volgograd", "Volgograd (VOG)"},  // 18
  {"Воркута", "Воркута (VKT)", 67.4886, 63.9931, "Vorkuta", "Vorkuta (VKT)"},  // 19
  {"Воронеж", "Воронеж (VOZ)", 51.8143, 39.2309, "Voronezh", "Voronezh (VOZ)"},  // 20
  {"Геленджик", "Геленджик (GDZ)", 44.5821, 38.0125, "Gelendzhik", "Gelendzhik (GDZ)"},  // 21
  {"Грозный", "Ахмат Кадыров (GRV)", 43.3881, 45.6998, "Grozny", "Akhmat Kadyrov Grozny (GRV)"},  // 22
  {"Екатеринбург", "Кольцово (SVX)", 56.7431, 60.8027, "Yekaterinburg", "Koltsovo (SVX)"},  // 23
  {"Енисейск", "Енисейск (EIE)", 58.4742, 92.1125, "Yeniseysk", "Yeniseysk (EIE)"},  // 24
  {"Жиганск", "Жиганск (ZIX)", 66.7965, 123.3610, "Zhigansk", "Zhigansk (ZIX)"},  // 25
  {"Зырянка", "Зырянка (ZKP)", 65.7485, 150.8889, "Zyryanka", "Zyryanka (ZKP)"},  // 26
  {"Иваново", "Иваново (IWA)", 56.9394, 40.9408, "Ivanovo", "Ivanovo South (IWA)"},  // 27
  {"Игарка", "Игарка (IAA)", 67.4372, 86.6219, "Igarka", "Igarka (IAA)"},  // 28
  {"Ижевск", "Ижевск (IJK)", 56.8345, 53.4622, "Izhevsk", "Izhevsk (IJK)"},  // 29
  {"Иркутск", "Иркутск (IKT)", 52.2667, 104.3956, "Irkutsk", "Irkutsk (IKT)"},  // 30
  {"Казань", "Казань (KZN)", 55.6062, 49.2787, "Kazan", "Kazan (KZN)"},  // 31
  {"Калининград", "Храброво (KGD)", 54.8916, 20.5986, "Kaliningrad", "Khrabrovo (KGD)"},  // 32
  {"Кемерово", "Кемерово (KEJ)", 55.2701, 86.1072, "Kemerovo", "Alexei Leonov Kemerovo (KEJ)"},  // 33
  {"Кепервеем", "Кепервеем (KPW)", 67.8450, 166.1400, "Keperveem", "Keperveem (KPW)"},  // 34
  {"Киров", "Киров (KVX)", 58.5039, 49.3478, "Kirov", "Pobedilovo (KVX)"},  // 35
  {"Когалым", "Когалым (KGP)", 62.1904, 74.5338, "Kogalym", "Kogalym (KGP)"},  // 36
  {"Комсомольск-на-Амуре", "Комсомольск-на-Амуре (KXK)", 50.4090, 136.9340, "Komsomolsk-on-Amur", "Komsomolsk-on-Amur (KXK)"},  // 37
  {"Кострома", "Кострома (KMW)", 57.7969, 41.0194, "Kostroma", "Kostroma Sokerkino (KMW)"},  // 38
  {"Котлас", "Котлас (KSZ)", 61.2358, 46.6975, "Kotlas", "Kotlas (KSZ)"},  // 39
  {"Краснодар", "Пашковский (KRR)", 45.0345, 39.1742, "Krasnodar", "Krasnodar Pashkovsky (KRR)"},  // 40
  {"Красноярск", "Емельяново (KJA)", 56.1757, 92.4858, "Krasnoyarsk", "Krasnoyarsk (KJA)"},  // 41
  {"Красноярск", "Черемшанка (KCY)", 56.1776, 92.5459, "Krasnoyarsk", "Krasnoyarsk Cheremshanka (KCY)"},  // 42
  {"Курган", "Курган (KRO)", 55.4753, 65.4156, "Kurgan", "Kurgan (KRO)"},  // 43
  {"Кызыл", "Кызыл (KYZ)", 51.6694, 94.4006, "Kyzyl", "Kyzyl (KYZ)"},  // 44
  {"Ленск", "Ленск (ULK)", 60.7236, 114.8253, "Lensk", "Lensk (ULK)"},  // 45
  {"Магадан", "Магадан (GDX)", 59.9110, 150.7200, "Magadan", "Sokol (GDX)"},  // 46
  {"Магас", "Магас (IGT)", 43.3233, 45.0126, "Magas", "Magas (IGT)"},  // 47
  {"Магнитогорск", "Магнитогорск (MQF)", 53.3920, 58.7552, "Magnitogorsk", "Magnitogorsk (MQF)"},  // 48
  {"Махачкала", "Уйташ (MCX)", 42.8168, 47.6523, "Makhachkala", "Makhachkala Uytash (MCX)"},  // 49
  {"Минеральные Воды", "Минеральные Воды (MRV)", 44.2251, 43.0819, "Mineralnye Vody", "Mineralnye Vody (MRV)"},  // 50
  {"Мирный", "Мирный (MJZ)", 62.5347, 114.0390, "Mirny", "Mirny (MJZ)"},  // 51
  {"Мома", "Мома (MQJ)", 66.4509, 143.2616, "Moma", "Moma (MQJ)"},  // 52
  {"Москва", "Внуково (VKO)", 55.5915, 37.2615, "Moscow", "Vnukovo (VKO)"},  // 53
  {"Москва", "Домодедово (DME)", 55.4088, 37.9063, "Moscow", "Domodedovo (DME)"},  // 54
  {"Москва", "Жуковский (ZIA)", 55.5533, 38.1500, "Moscow", "Zhukovsky (ZIA)"},  // 55
  {"Москва", "Шереметьево (SVO)", 55.9775, 37.3867, "Moscow", "Sheremetyevo (SVO)"},  // 56
  {"Мурманск", "Мурманск (MMK)", 68.7817, 32.7508, "Murmansk", "Emperor Nicholas II Murmansk (MMK)"},  // 57
  {"Надым", "Надым (NYM)", 65.4809, 72.6989, "Nadym", "Nadym (NYM)"},  // 58
  {"Нальчик", "Нальчик (NAL)", 43.5129, 43.6366, "Nalchik", "Nalchik (NAL)"},  // 59
  {"Нарьян-Мар", "Нарьян-Мар (NNM)", 67.6400, 53.1219, "Naryan-Mar", "Naryan Mar (NNM)"},  // 60
  {"Нерюнгри", "Нерюнгри (NER)", 56.9139, 124.9140, "Neryungri", "Chulman (NER)"},  // 61
  {"Нижневартовск", "Нижневартовск (NJC)", 60.9493, 76.4836, "Nizhnevartovsk", "Nizhnevartovsk (NJC)"},  // 62
  {"Нижнекамск", "Нижнекамск (NBC)", 55.5647, 52.0925, "Nizhnekamsk", "Begishevo (NBC)"},  // 63
  {"Нижний Новгород", "Стригино (GOJ)", 56.2274, 43.7852, "Nizhny Novgorod", "Nizhny Novgorod / Strigino (GOJ)"},  // 64
  {"Николаевск-на-Амуре", "Николаевск-на-Амуре (NLI)", 53.1550, 140.6500, "Nikolayevsk-on-Amur", "Nikolayevsk-na-Amure (NLI)"},  // 65
  {"Новокузнецк", "Новокузнецк (NOZ)", 53.8114, 86.8772, "Novokuznetsk", "Spichenkovo (NOZ)"},  // 66
  {"Новосибирск", "Толмачёво (OVB)", 55.0198, 82.6187, "Novosibirsk", "Novosibirsk Tolmachevo (OVB)"},  // 67
  {"Новый Уренгой", "Новый Уренгой (NUX)", 66.0694, 76.5203, "Novy Urengoy", "Novy Urengoy (NUX)"},  // 68
  {"Норильск", "Норильск (NSK)", 69.3080, 87.3259, "Norilsk", "Alykel (NSK)"},  // 69
  {"Ноябрьск", "Ноябрьск (NOJ)", 63.1833, 75.2700, "Noyabrsk", "Noyabrsk (NOJ)"},  // 70
  {"Нягань", "Нягань (NYA)", 62.1100, 65.6150, "Nyagan", "Nyagan (NYA)"},  // 71
  {"Олёкминск", "Олёкминск (OLZ)", 60.4018, 120.4761, "Olyokminsk", "Olyokminsk (OLZ)"},  // 72
  {"Омск", "Центральный (OMS)", 54.9631, 73.3124, "Omsk", "Omsk Central (OMS)"},  // 73
  {"Оренбург", "Оренбург (REN)", 51.7927, 55.4572, "Orenburg", "Orenburg Central (REN)"},  // 74
  {"Орск", "Орск (OSW)", 51.0725, 58.5956, "Orsk", "Orsk (OSW)"},  // 75
  {"Охотск", "Охотск (OHO)", 59.4101, 143.0565, "Okhotsk", "Okhotsk (OHO)"},  // 76
  {"Певек", "Певек (PWE)", 69.7833, 170.5970, "Pevek", "Pevek (PWE)"},  // 77
  {"Пенза", "Пенза (PEZ)", 53.1106, 45.0211, "Penza", "Penza (PEZ)"},  // 78
  {"Пермь", "Пермь (PEE)", 57.9145, 56.0212, "Perm", "Perm (PEE)"},  // 79
  {"Петрозаводск", "Петрозаводск (PES)", 61.8852, 34.1547, "Petrozavodsk", "Petrozavodsk (PES)"},  // 80
  {"Петропавловск-Камчатский", "Елизово (PKC)", 53.1687, 158.4511, "Petropavlovsk-Kamchatsky", "Yelizovo (PKC)"},  // 81
  {"Печора", "Печора (PEX)", 65.1211, 57.1308, "Pechora", "Pechora (PEX)"},  // 82
  {"Полярный", "Полярный (PYJ)", 66.4004, 112.0300, "Polyarny", "Polyarny (PYJ)"},  // 83
  {"Псков", "Псков (PKV)", 57.7813, 28.3938, "Pskov", "Princess Olga Pskov (PKV)"},  // 84
  {"Ростов-на-Дону", "Платов (ROV)", 47.4939, 39.9247, "Rostov-on-Don", "Platov (ROV)"},  // 85
  {"Сабетта", "Сабетта (SBT)", 71.2192, 72.0522, "Sabetta", "Sabetta (SBT)"},  // 86
  {"Салехард", "Салехард (SLY)", 66.5908, 66.6110, "Salekhard", "Salekhard (SLY)"},  // 87
  {"Самара", "Курумоч (KUF)", 53.5049, 50.1643, "Samara", "Kurumoch (KUF)"},  // 88
  {"Санкт-Петербург", "Пулково (LED)", 59.8003, 30.2625, "Saint Petersburg", "Pulkovo (LED)"},  // 89
  {"Саранск", "Саранск (SKX)", 54.1251, 45.2123, "Saransk", "Saransk (SKX)"},  // 90
  {"Саратов", "Гагарин (GSV)", 51.7128, 46.1711, "Saratov", "Gagarin (GSV)"},  // 91
  {"Саскылах", "Саскылах (SYS)", 71.9279, 114.0800, "Saskylakh", "Saskylakh (SYS)"},  // 92
  {"Северо-Енисейский", "Северо-Енисейский (VEO)", 60.3733, 93.0117, "Severo-Yeniseysk", "Severo-Yeniseysk (VEO)"},  // 93
  {"Советский", "Советский (OVS)", 61.3266, 63.6019, "Sovetskiy", "Sovetskiy (OVS)"},  // 94
  {"Сочи", "Сочи (AER)", 43.4499, 39.9566, "Sochi", "Sochi (AER)"},  // 95
  {"Среднеколымск", "Среднеколымск (SEK)", 67.4805, 153.7364, "Srednekolymsk", "Srednekolymsk (SEK)"},  // 96
  {"Ставрополь", "Ставрополь (STW)", 45.1092, 42.1128, "Stavropol", "Stavropol Shpakovskoye (STW)"},  // 97
  {"Сургут", "Сургут (SGC)", 61.3405, 73.4058, "Surgut", "Surgut (SGC)"},  // 98
  {"Сыктывкар", "Сыктывкар (SCW)", 61.6470, 50.8451, "Syktyvkar", "Syktyvkar (SCW)"},  // 99
  {"Тикси", "Тикси (IKS)", 71.6977, 128.9030, "Tiksi", "Tiksi (IKS)"},  // 100
  {"Тобольск", "Тобольск (RMZ)", 58.0597, 68.3480, "Tobolsk", "Tobolsk Remezov (RMZ)"},  // 101
  {"Томск", "Томск (TOF)", 56.3803, 85.2083, "Tomsk", "Tomsk Kamov (TOF)"},  // 102
  {"Тюмень", "Рощино (TJM)", 57.1790, 65.3277, "Tyumen", "Roshchino (TJM)"},  // 103
  {"Улан-Удэ", "Улан-Удэ (UUD)", 51.8086, 107.4397, "Ulan-Ude", "Baikal (UUD)"},  // 104
  {"Ульяновск", "Ульяновск (ULV)", 54.2702, 48.2256, "Ulyanovsk", "Ulyanovsk Baratayevka (ULV)"},  // 105
  {"Ульяновск", "Ульяновск (ULY)", 54.4010, 48.8027, "Ulyanovsk", "Ulyanovsk Vostochny (ULY)"},  // 106
  {"Урай", "Урай (URJ)", 60.1033, 64.8267, "Uray", "Uray (URJ)"},  // 107
  {"Усинск", "Усинск (USK)", 66.0047, 57.3672, "Usinsk", "Usinsk (USK)"},  // 108
  {"Усть-Кут", "Усть-Кут (UKX)", 56.8567, 105.7300, "Ust-Kut", "Ust-Kut (UKX)"},  // 109
  {"Усть-Нера", "Усть-Нера (USR)", 64.5500, 143.1150, "Ust-Nera", "Ust-Nera (USR)"},  // 110
  {"Уфа", "Уфа (UFA)", 54.5575, 55.8744, "Ufa", "Ufa (UFA)"},  // 111
  {"Ухта", "Ухта (UCT)", 63.5669, 53.8047, "Ukhta", "Ukhta (UCT)"},  // 112
  {"Хабаровск", "Хабаровск (Новый) (KHV)", 48.5283, 135.1886, "Khabarovsk", "Khabarovsk Novy (KHV)"},  // 113
  {"Ханты-Мансийск", "Ханты-Мансийск (HMA)", 61.0285, 69.0861, "Khanty-Mansiysk", "Khanty Mansiysk (HMA)"},  // 114
  {"Хатанга", "Хатанга (HTG)", 71.9781, 102.4910, "Khatanga", "Khatanga (HTG)"},  // 115
  {"Чебоксары", "Чебоксары (CSY)", 56.0903, 47.3473, "Cheboksary", "Cheboksary (CSY)"},  // 116
  {"Челябинск", "Челябинск (CEK)", 55.3031, 61.5049, "Chelyabinsk", "Kurchatov Chelyabinsk (CEK)"},  // 117
  {"Череповец", "Череповец (CEE)", 59.2736, 38.0158, "Cherepovets", "Cherepovets (CEE)"},  // 118
  {"Черский", "Черский (CYX)", 68.7406, 161.3380, "Cherskiy", "Cherskiy (CYX)"},  // 119
  {"Чита", "Чита (HTA)", 52.0248, 113.3058, "Chita", "Chita-Kadala (HTA)"},  // 120
  {"Чокурдах", "Чокурдах (CKH)", 70.6231, 147.9020, "Chokurdakh", "Chokurdakh (CKH)"},  // 121
  {"Элиста", "Элиста (ESL)", 46.3739, 44.3309, "Elista", "Elista (ESL)"},  // 122
  {"Южно-Сахалинск", "Южно-Сахалинск (UUS)", 46.8855, 142.7175, "Yuzhno-Sakhalinsk", "Yuzhno-Sakhalinsk (UUS)"},  // 123
  {"Якутск", "Якутск (YKS)", 62.0933, 129.7710, "Yakutsk", "Platon Oyunsky Yakutsk (YKS)"},  // 124
  {"Ярославль", "Туношна (IAR)", 57.5607, 40.1574, "Yaroslavl", "Golden Ring Yaroslavl (IAR)"},  // 125
  {"Абу-Даби", "Абу-Даби (AUH)", 24.4410, 54.6492, "Abu Dhabi", "Zayed (AUH)"},  // 126
  {"Аддис-Абеба", "Боле (ADD)", 8.9779, 38.7993, "Addis Ababa", "Addis Ababa Bole (ADD)"},  // 127
  {"Амстердам", "Схипхол (AMS)", 52.3086, 4.7639, "Amsterdam", "Amsterdam Airport Schiphol (AMS)"},  // 128
  {"Атланта", "Хартсфилд-Джексон (ATL)", 33.6367, -84.4281, "Atlanta", "Hartsfield Jackson Atlanta (ATL)"},  // 129
  {"Бангкок", "Суварнабхуми (BKK)", 13.6811, 100.7470, "Bangkok", "Suvarnabhumi (BKK)"},  // 130
  {"Барселона", "Эль-Прат (BCN)", 41.2971, 2.0785, "Barcelona", "Josep Tarradellas Barcelona-El Prat (BCN)"},  // 131
  {"Бишкек", "Манас (BSZ)", 43.0613, 74.4776, "Bishkek", "Manas (BSZ)"},  // 132
  {"Богота", "Эль-Дорадо (BOG)", 4.7016, -74.1469, "Bogota", "El Dorado (BOG)"},  // 133
  {"Буэнос-Айрес", "Эсейса (EZE)", -34.8222, -58.5358, "Buenos Aires", "Ezeiza Airport - Ministro Pistarini (EZE)"},  // 134
  {"Вена", "Швехат (VIE)", 48.1103, 16.5697, "Vienna", "Vienna (VIE)"},  // 135
  {"Гонконг", "Чхеклапкок (HKG)", 22.3118, 113.9149, "Hong Kong", "Hong Kong (HKG)"},  // 136
  {"Гуанчжоу", "Байюнь (CAN)", 23.3924, 113.2990, "Guangzhou", "Guangzhou Baiyun (CAN)"},  // 137
  {"Даллас", "Даллас/Форт-Уэрт (DFW)", 32.8968, -97.0380, "Dallas", "Dallas Fort Worth (DFW)"},  // 138
  {"Денвер", "Денвер (DEN)", 39.8600, -104.6738, "Denver", "Denver (DEN)"},  // 139
  {"Джидда", "Король Абдулазиз (JED)", 21.6802, 39.1574, "Jeddah", "King Abdulaziz (JED)"},  // 140
  {"Доха", "Хамад (DOH)", 25.2731, 51.6081, "Doha", "Hamad (DOH)"},  // 141
  {"Дубай", "Дубай (DXB)", 25.2498, 55.3710, "Dubai", "Dubai (DXB)"},  // 142
  {"Йоханнесбург", "О. Р. Тамбо (JNB)", -26.1401, 28.2468, "Johannesburg", "O.R. Tambo (JNB)"},  // 143
  {"Каир", "Каир (CAI)", 30.1115, 31.3967, "Cairo", "Cairo (CAI)"},  // 144
  {"Каракол", "Каракол (IKG)", 42.5081, 78.4078, "Karakol", "Karakol (IKG)"},  // 145
  {"Копенгаген", "Каструп (CPH)", 55.6179, 12.6560, "Copenhagen", "Copenhagen Kastrup (CPH)"},  // 146
  {"Куала-Лумпур", "Куала-Лумпур (KUL)", 2.7456, 101.7100, "Kuala Lumpur", "Kuala Lumpur (KUL)"},  // 147
  {"Лас-Вегас", "Харри Рид (LAS)", 36.0834, -115.1518, "Las Vegas", "Harry Reid (LAS)"},  // 148
  {"Лима", "Хорхе Чавес (LIM)", -12.0219, -77.1143, "Lima", "Jorge Chávez (LIM)"},  // 149
  {"Лондон", "Хитроу (LHR)", 51.4707, -0.4599, "London", "London Heathrow (LHR)"},  // 150
  {"Лос-Анджелес", "Лос-Анджелес (LAX)", 33.9425, -118.4080, "Los Angeles", "Los Angeles (LAX)"},  // 151
  {"Мадрид", "Барахас (MAD)", 40.4934, -3.5722, "Madrid", "Adolfo Suárez Madrid–Barajas (MAD)"},  // 152
  {"Майами", "Майами (MIA)", 25.7960, -80.2898, "Miami", "Miami (MIA)"},  // 153
  {"Мельбурн", "Таллаварин (MEL)", -37.6707, 144.8379, "Melbourne", "Melbourne (MEL)"},  // 154
  {"Мумбаи", "Чхатрапати Шиваджи (BOM)", 19.0887, 72.8679, "Mumbai", "Chhatrapati Shivaji Maharaj (BOM)"},  // 155
  {"Мюнхен", "Мюнхен (MUC)", 48.3538, 11.7861, "Munich", "Munich (MUC)"},  // 156
  {"Найроби", "Джомо Кениата (NBO)", -1.3189, 36.9282, "Nairobi", "Jomo Kenyatta (NBO)"},  // 157
  {"Нью-Дели", "Индира Ганди (DEL)", 28.5556, 77.0952, "New Delhi", "Indira Gandhi (DEL)"},  // 158
  {"Нью-Йорк", "имени Джона Кеннеди (JFK)", 40.6394, -73.7793, "New York", "John F. Kennedy (JFK)"},  // 159
  {"Окленд", "Окленд (AKL)", -37.0120, 174.7863, "Auckland", "Auckland (AKL)"},  // 160
  {"Ош", "Ош (OSS)", 40.6090, 72.7933, "Osh", "Osh (OSS)"},  // 161
  {"Париж", "Шарль-де-Голль (CDG)", 49.0090, 2.5541, "Paris", "Charles de Gaulle (CDG)"},  // 162
  {"Пекин", "Столичный (PEK)", 40.0773, 116.5967, "Beijing", "Beijing Capital (PEK)"},  // 163
  {"Рим", "Фьюмичино (FCO)", 41.8045, 12.2520, "Rome", "Rome–Fiumicino Leonardo da Vinci (FCO)"},  // 164
  {"Сан-Паулу", "Гуарульюс (GRU)", -23.4313, -46.4700, "Sao Paulo", "São Paulo/Guarulhos–Governor André Franco Montoro (GRU)"},  // 165
  {"Сан-Франциско", "Сан-Франциско (SFO)", 37.6198, -122.3748, "San Francisco", "San Francisco (SFO)"},  // 166
  {"Сантьяго", "Артуро Мерино Бенитес (SCL)", -33.3930, -70.7858, "Santiago", "Comodoro Arturo Merino Benítez (SCL)"},  // 167
  {"Сеул", "Инчхон (ICN)", 37.4691, 126.4510, "Seoul", "Incheon (ICN)"},  // 168
  {"Сидней", "Кингсфорд Смит (SYD)", -33.9461, 151.1770, "Sydney", "Sydney Kingsford Smith (SYD)"},  // 169
  {"Сингапур", "Чанги (SIN)", 1.3502, 103.9940, "Singapore", "Singapore Changi (SIN)"},  // 170
  {"Сиэтл", "Сиэтл-Таком (SEA)", 47.4479, -122.3103, "Seattle", "Seattle–Tacoma (SEA)"},  // 171
  {"Стамбул", "Стамбул (IST)", 41.2749, 28.7321, "Istanbul", "İstanbul (IST)"},  // 172
  {"Стокгольм", "Арланда (ARN)", 59.6485, 17.9288, "Stockholm", "Stockholm-Arlanda (ARN)"},  // 173
  {"Тайбэй", "Таоюань (TPE)", 25.0777, 121.2330, "Taipei", "Taiwan Taoyuan (TPE)"},  // 174
  {"Тамчы", "Иссык-Куль (IKU)", 42.5856, 76.7012, "Tamchy", "Issyk-Kul (IKU)"},  // 175
  {"Тель-Авив", "Бен-Гурион (TLV)", 32.0114, 34.8867, "Tel Aviv", "Ben Gurion (TLV)"},  // 176
  {"Токио", "Нарита (NRT)", 35.7686, 140.3887, "Tokyo", "Narita (NRT)"},  // 177
  {"Токио", "Ханэда (HND)", 35.5497, 139.7870, "Tokyo", "Tokyo Haneda (HND)"},  // 178
  {"Торонто", "Пирсон (YYZ)", 43.6759, -79.6294, "Toronto", "Toronto Pearson (YYZ)"},  // 179
  {"Финикс", "Скай-Харбор (PHX)", 33.4353, -112.0059, "Phoenix", "Phoenix Sky Harbor (PHX)"},  // 180
  {"Франкфурт-на-Майне", "Франкфурт (FRA)", 50.0267, 8.5584, "Frankfurt", "Frankfurt Main (FRA)"},  // 181
  {"Хьюстон", "Джорджа Буша (IAH)", 29.9844, -95.3414, "Houston", "George Bush Intercontinental (IAH)"},  // 182
  {"Цюрих", "Цюрих (ZRH)", 47.4581, 8.5481, "Zurich", "Zürich (ZRH)"},  // 183
  {"Чикаго", "О’Хэр (ORD)", 41.9786, -87.9048, "Chicago", "Chicago O'Hare (ORD)"},  // 184
  {"Чэнду", "Тяньфу (CTU)", 30.5583, 103.9460, "Chengdu", "Chengdu Shuangliu (CTU)"},  // 185
  {"Шанхай", "Пудун (PVG)", 31.1434, 121.8050, "Shanghai", "Shanghai Pudong (PVG)"},  // 186
  {"Шарлотт", "Шарлотт Дуглас (CLT)", 35.2140, -80.9431, "Charlotte", "Charlotte Douglas (CLT)"},  // 187
  {"Шэньчжэнь", "Баоань (SZX)", 22.6395, 113.8033, "Shenzhen", "Shenzhen Bao'an (SZX)"},  // 188
  {"Эр-Рияд", "Король Халид (RUH)", 24.9576, 46.6988, "Riyadh", "King Khalid (RUH)"},  // 189
};

// Название города для экрана: в cfgCity хранится русское название,
// в английском интерфейсе показываем английский вариант из таблицы.
String displayCityName(const String& stored) {
  if (cfgLang != 1) return stored;
  for (size_t i = 0; i < sizeof(CAPITAL_AIRPORTS) / sizeof(CAPITAL_AIRPORTS[0]); i++) {
    if (stored == CAPITAL_AIRPORTS[i].city) return String(CAPITAL_AIRPORTS[i].cityEn);
  }
  return stored;
}
constexpr int CAPITAL_AIRPORT_COUNT = sizeof(CAPITAL_AIRPORTS) / sizeof(CAPITAL_AIRPORTS[0]);

WebServer server(80);
Preferences preferences;

// Настройки, редактируемые через веб-интерфейс и сохраняемые во flash.
String cfgWifiSsid, cfgWifiPassword, cfgOpenSkyClientId, cfgOpenSkyClientSecret;
bool cfgStaticIpEnabled = false;
String cfgStaticIp = "192.168.0.80", cfgGateway = "192.168.0.1", cfgSubnet = "255.255.255.0", cfgDns1 = "192.168.0.1", cfgDns2 = "8.8.8.8";
String cfgCity = "Калининград";
String cfgAirportCode = "KGD";   // IATA-код выбранного аэропорта, например SVO
double cfgCenterLat = 54.8916;
double cfgCenterLon = 20.5986;
int cfgDefaultRadiusIndex = RADAR_DEFAULT_RADIUS_INDEX;
unsigned long cfgOpenSkyIntervalMs = OPENSKY_INTERVAL_MS;  // интервал опроса OpenSky, мс
String apiStatus = "API не настроен";
String lastApiError = "";
// Последний результат каждого источника: -1 — ещё не проверялся, 0 — нет ответа, 1 — ответ ОК.
int sourceLastResult[9] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
// Диагностика источников с последнего запуска: попытки, результаты, количество бортов и свежесть позиций.
static const int SOURCE_DIAG_COUNT = 9;
unsigned long sourceDiagLastAttemptAt[SOURCE_DIAG_COUNT] = {0,0,0,0,0,0,0,0,0};
unsigned long sourceDiagLastSuccessAt[SOURCE_DIAG_COUNT] = {0,0,0,0,0,0,0,0,0};
int sourceDiagHttpCode[SOURCE_DIAG_COUNT] = {0,0,0,0,0,0,0,0,0};
int sourceDiagReceivedTotal[SOURCE_DIAG_COUNT] = {0,0,0,0,0,0,0,0,0};
int sourceDiagAccepted[SOURCE_DIAG_COUNT] = {0,0,0,0,0,0,0,0,0};
float sourceDiagCurrentFreshAge[SOURCE_DIAG_COUNT] = {-1,-1,-1,-1,-1,-1,-1,-1,-1};
float sourceDiagLastFreshAge[SOURCE_DIAG_COUNT] = {-1,-1,-1,-1,-1,-1,-1,-1,-1};
char sourceDiagLastError[SOURCE_DIAG_COUNT][96] = {{0}};

// fr24-rest-Test uses its own polling state but merges accepted aircraft into the common radar list.
struct Fr24RestTestStats {
  int httpCode = 0;
  int received = 0;
  int validPositions = 0;
  int withHeading = 0;
  int withAltitude = 0;
  int withSpeed = 0;
  int withRegistration = 0;
  int withCallsign = 0;
  int withAircraftModel = 0;
  int withOrigin = 0;
  int withDestination = 0;
  int withFlightNumber = 0;
  int withRadar = 0;
  unsigned long lastAttemptAt = 0;
  unsigned long lastSuccessAt = 0;
  int lastResult = -1;
  char lastError[96] = {0};
};
Fr24RestTestStats fr24RestTestStats;

bool apMode = false;
unsigned long lastWifiAttempt = 0;
// Аварийная точка RADAR: первые 10 минут после успешного подключения к домашнему Wi-Fi.
constexpr unsigned long RADAR_AP_GRACE_MS = 10UL * 60UL * 1000UL;
bool radarApEnabled = false;
bool radarApGraceActive = false;
unsigned long radarApGraceStartedAt = 0;
void startRadarAccessPoint(bool timedGrace) {
  if (!radarApEnabled) {
#if FIRMWARE_MAC_PROTECTION == 1
    WiFi.mode(firmwareLicenseRestricted ? WIFI_AP : WIFI_AP_STA);
#else
    WiFi.mode(WIFI_AP_STA);
#endif
    radarApEnabled = WiFi.softAP("RADAR", effectiveRadarApPassword());
    if (radarApEnabled) Serial.printf("Точка RADAR включена: http://%s\n", WiFi.softAPIP().toString().c_str());
  }
  radarApGraceActive = timedGrace && radarApEnabled;
  radarApGraceStartedAt = radarApGraceActive ? millis() : 0;
}
bool homeNetworkAddressLooksUsable() {
  if (WiFi.status() != WL_CONNECTED) return false;
  const IPAddress ip = WiFi.localIP();
  const IPAddress gateway = WiFi.gatewayIP();
  const IPAddress mask = WiFi.subnetMask();
  if (ip == IPAddress(0, 0, 0, 0) || gateway == IPAddress(0, 0, 0, 0) ||
      mask == IPAddress(0, 0, 0, 0)) return false;
  // Если статический IP не относится к подсети шлюза, не отключаем аварийную сеть.
  for (int i = 0; i < 4; ++i) {
    if ((ip[i] & mask[i]) != (gateway[i] & mask[i])) return false;
  }
  return true;
}
void manageRadarAccessPoint() {
#if FIRMWARE_MAC_PROTECTION == 1
  if (firmwareLicenseRestricted) {
    if (!radarApEnabled) startRadarAccessPoint(false);
    return;  // В лицензированном автономном режиме точка RADAR не отключается.
  }
#endif
  const bool homeConnected = homeNetworkAddressLooksUsable();
  if (!homeConnected) {
    // При потере домашней сети аварийная точка включается и остаётся доступной.
    radarApGraceActive = false;
    if (!radarApEnabled) startRadarAccessPoint(false);
    return;
  }
  if (!radarApEnabled) return;
  // Если домашняя сеть восстановилась после обрыва, даём ещё 10 минут на настройку.
  if (!radarApGraceActive) {
    radarApGraceActive = true;
    radarApGraceStartedAt = millis();
  }
  if (millis() - radarApGraceStartedAt >= RADAR_AP_GRACE_MS) {
    WiFi.softAPdisconnect(true);
    radarApEnabled = false;
    radarApGraceActive = false;
    WiFi.mode(WIFI_STA);
    Serial.println("Домашний Wi-Fi работает 10 минут; точка RADAR отключена.");
  }
}
bool bootNetworkSplashActive = false;
bool bootNetworkWaitForClock = false;  // нет домашнего Wi-Fi: ждать BOOT или 5 минут, затем открыть часы
unsigned long bootNetworkSplashUntil = 0;

bool apiConfigured() {
  return cfgOpenSkyClientId.length() > 0 &&
         cfgOpenSkyClientSecret.length() > 0;
}

String airportCodeOf(const char* airport);
void loadSettings() {
  preferences.begin("deskradar", true);
  cfgWifiSsid = preferences.getString("ssid", WIFI_SSID);
  cfgWifiPassword = preferences.getString("wpass", WIFI_PASSWORD);
  cfgStaticIpEnabled = preferences.getBool("st_ip_on", false);
  cfgStaticIp = preferences.getString("st_ip", "192.168.0.80");
  cfgGateway = preferences.getString("st_gw", "192.168.0.1");
  cfgSubnet = preferences.getString("st_mask", "255.255.255.0");
  cfgDns1 = preferences.getString("st_dns1", "192.168.0.1");
  cfgDns2 = preferences.getString("st_dns2", "8.8.8.8");
  cfgOpenSkyClientId = preferences.getString("osid", OPENSKY_CLIENT_ID);
  cfgOpenSkyClientSecret = preferences.getString("ossec", OPENSKY_CLIENT_SECRET);
  cfgCity = preferences.getString("city", "Калининград");
  cfgAirportCode = preferences.getString("apt", "KGD");
  cfgCenterLat = preferences.getDouble("lat", 54.8916);
  cfgCenterLon = preferences.getDouble("lon", 20.5986);
  cfgDefaultRadiusIndex = preferences.getInt("radius", RADAR_DEFAULT_RADIUS_INDEX);
  cfgOpenSkyIntervalMs = (unsigned long)preferences.getInt("osintms", (int)OPENSKY_INTERVAL_MS);
  cfgUnits = preferences.getInt("units", 0);
  cfgLang = preferences.getInt("lang", 0);
  if (cfgLang != 0 && cfgLang != 1) cfgLang = 0;
  cfgCustomRangeKm = preferences.getInt("customkm", 0);
  cfgTzMin = preferences.getInt("tzmin", 420);
  if (cfgTzMin < -720 || cfgTzMin > 840) cfgTzMin = 420;
  cfgAutoSync = preferences.getInt("autosync", 1) != 0;
  cfgNtpServer = preferences.getString("ntpserver", "pool.ntp.org");
  if (cfgNtpServer.length() == 0) cfgNtpServer = "pool.ntp.org";
  cfgStartMode = preferences.getInt("mode", 0) == 1 ? 1 : 0;
  cfgClockStyle = preferences.getInt("clockstyle", 1);
  cfgHorizonMotion = preferences.getInt("hormove", 1) != 0;
  cfgGyroMotion = preferences.getInt("gyromove", 1) != 0;
  cfgIlsMove = preferences.getInt("ilsmove", 1) != 0;
  cfgTerrainMove = preferences.getInt("terrmove", 1) != 0;
  cfgWxProvider = preferences.getInt("wxprov", 3);
  if (cfgWxProvider < 0 || cfgWxProvider >= WX_PROVIDER_COUNT) cfgWxProvider = 0;
  cfgWxKeyOwm = preferences.getString("wxowm", "");
  cfgWxKeyWs = preferences.getString("wxws", "");
  cfgWxFahrenheit = preferences.getInt("wxtemp", 0) == 1;
  cfgWxMmHg = preferences.getInt("wxpress", 0) == 1;
  cfgClockMask = (uint16_t)preferences.getInt("clockmask", 0x3FFF);
  // Миграция: прежняя маска «все 8 стилей» (0xFF) и пустая означают «все стили».
  if (cfgClockMask == 0x7D || cfgClockMask == 0xFF || (cfgClockMask & 0x3FFF) == 0) cfgClockMask = 0x3FFF;
  cfgClockMask &= 0x3FFF;
  cfgClockAuto = preferences.getInt("clockauto", 0) != 0;
  int nightLegacy = preferences.getInt("nightoff", 0);  // старый общий флаг, если отдельных ещё нет
  cfgNightOffClock = preferences.getInt("noclk", nightLegacy) != 0;
  cfgNightOffRadar = preferences.getInt("norad", nightLegacy) != 0;
  cfgNightStartMin = constrain(preferences.getInt("brnst", 1320), 0, 1439);
  cfgDayStartMin = constrain(preferences.getInt("brdst", 420), 0, 1439);
  clockAutoActive = cfgClockAuto && preferences.getInt("clockautoact", 1) != 0;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    String k = "cdur" + String(i);
    int d = preferences.getInt(k.c_str(), 30);
    cfgClockDur[i] = (d >= 3 && d <= 3600) ? d : 30;
  }
  cfgOpenSkyEnabled = preferences.getInt("osenabled", 0) != 0;
  cfgAdsbFiEnabled = preferences.getInt("adsbon", 1) != 0;
  cfgAdsbFiIntervalMs = (unsigned long)preferences.getInt("adsbms", 10000);
  if (cfgAdsbFiIntervalMs < 10000 || cfgAdsbFiIntervalMs > 3600000) cfgAdsbFiIntervalMs = 10000;
  cfgAirplanesEnabled = preferences.getInt("aplon", 0) != 0;
  cfgAirplanesIntervalMs = (unsigned long)preferences.getInt("aplms", 10000);
  if (cfgAirplanesIntervalMs < 10000 || cfgAirplanesIntervalMs > 3600000) cfgAirplanesIntervalMs = 10000;
  cfgAdsbLolEnabled = preferences.getInt("lolon", 0) != 0;
  cfgAdsbLolIntervalMs = (unsigned long)preferences.getInt("lolms", 12000);
  if (cfgAdsbLolIntervalMs < 10000 || cfgAdsbLolIntervalMs > 3600000) cfgAdsbLolIntervalMs = 10000;
  cfgAdsbOneEnabled = preferences.getInt("oneon", 0) != 0;
  cfgAdsbOneIntervalMs = (unsigned long)preferences.getInt("onems", 10000);
  if (cfgAdsbOneIntervalMs < 10000 || cfgAdsbOneIntervalMs > 3600000) cfgAdsbOneIntervalMs = 10000;
  cfgFr24Enabled = preferences.getInt("fr24on", 0) != 0;
  cfgFr24IntervalMs = (unsigned long)preferences.getInt("fr24ms", 60000);
  if (cfgFr24IntervalMs < 30000 || cfgFr24IntervalMs > 3600000) cfgFr24IntervalMs = 60000;
  cfgFr24Token = preferences.getString("fr24tok", "");
  cfgFr24sEnabled = preferences.getInt("f24son", 0) != 0;
  cfgFr24sHost = preferences.getString("f24shost", "");
  cfgFr24sPort = preferences.getInt("f24sport", 8765);
  if (cfgFr24sPort < 1 || cfgFr24sPort > 65535) cfgFr24sPort = 8765;
  cfgFr24sPrimaryEnabled = preferences.getBool("f24s1on", true);
  cfgFr24sHost2 = preferences.getString("f24sh2", "");
  cfgFr24sPort2 = preferences.getInt("f24sp2", 8765);
  if (cfgFr24sPort2 < 1 || cfgFr24sPort2 > 65535) cfgFr24sPort2 = 8765;
  cfgFr24sEnabled2 = preferences.getBool("f24s2on", false);
  cfgFr24sHost3 = preferences.getString("f24sh3", "");
  cfgFr24sPort3 = preferences.getInt("f24sp3", 8765);
  if (cfgFr24sPort3 < 1 || cfgFr24sPort3 > 65535) cfgFr24sPort3 = 8765;
  cfgFr24sEnabled3 = preferences.getBool("f24s3on", false);
  cfgFr24sIntervalMs = (unsigned long)preferences.getInt("f24sms", (int)FR24_STANDARD_DEFAULT_INTERVAL_MS);
  if (cfgFr24sIntervalMs < FR24_STANDARD_MIN_INTERVAL_MS || cfgFr24sIntervalMs > FR24_STANDARD_MAX_INTERVAL_MS) cfgFr24sIntervalMs = FR24_STANDARD_DEFAULT_INTERVAL_MS;
  cfgFr24RestTestEnabled = preferences.getBool("fr24rt_on", false);
  cfgFr24RestTestIntervalMs = (unsigned long)preferences.getInt("fr24rt_ms", 30000);
  if (cfgFr24RestTestIntervalMs < 15000 || cfgFr24RestTestIntervalMs > 3600000) cfgFr24RestTestIntervalMs = 30000;
  cfgFr24WebEnabled = preferences.getBool("fr24webon", false);
  cfgFr24WebIntervalMs = (unsigned long)preferences.getInt("fr24webms", 120000);
  if (cfgFr24WebIntervalMs < 10000 || cfgFr24WebIntervalMs > 3600000) cfgFr24WebIntervalMs = 120000;
  const int fr24ConfigVersion = preferences.getInt("fr24cfgv", 0);
  cfgFlyItalyEnabled = preferences.getInt("flyon", 0) != 0;
  cfgFlyItalyKey = preferences.getString("flykey", "");
  cfgStadiaKey = preferences.getString("stadiakey", "");
  cfgLabelMask = preferences.getInt("lblmask", 0x45) & 0x7F;
  cfgShowAircraftType = preferences.getBool("showtype", true);
  cfgShowFlightNumber = preferences.getBool("showfl", false);
  cfgShowRegistration = preferences.getBool("showreg", false);
  cfgShowGroundLabel = preferences.getBool("showgndlbl", false);
  cfgShowAgeLabel = preferences.getBool("showagelbl", false);
  const int aircraftLabelsVersion = preferences.getInt("lblver", 0);
  cfgLabelUnits = preferences.getInt("lblunit", 0) == 1 ? 1 : 0;
  cfgLabelFont = preferences.getInt("lblfont", 1);
  if (cfgLabelFont != 1 && cfgLabelFont != 2 && cfgLabelFont != 4) cfgLabelFont = 1;
  cfgAircraftIcon = preferences.getInt("acicon", 0);
  if (cfgAircraftIcon != 0 && cfgAircraftIcon != 1) cfgAircraftIcon = 0;
  cfgAircraftIconSize = preferences.getInt("acsize", 2);
  if (cfgAircraftIconSize < 1 || cfgAircraftIconSize > 3) cfgAircraftIconSize = 2;
  cfgSelectedAircraftIcao = preferences.getString("selicao", "");
  cfgSelectedAircraftIcao.toLowerCase();
  cfgTrackSelected = preferences.getInt("trksel", 0) != 0;
  cfgHideGroundAircraft = preferences.getBool("hidegnd", false);
  cfgHideSpeedBelowKmh = constrain(preferences.getInt("hidespd", 150), 0, 300);
  cfgMaxLabels = constrain(preferences.getInt("maxlbl", 5), 1, MAX_LABELS);
  if (cfgSelectedAircraftIcao.length() != 0) {
    if (!selectionIdValid(cfgSelectedAircraftIcao)) cfgSelectedAircraftIcao = "";
  }
  cfgTrailsEnabled = preferences.getInt("trailon", 0) != 0;
  cfgMapEnabled = preferences.getInt("mapon", RADAR_MAP_ENABLED ? 1 : 0) != 0;
  cfgAirportsEnabled = preferences.getInt("apton", 1) != 0;
  cfgTrailDurationSec = preferences.getInt("trailsec", 120);
  if (cfgTrailDurationSec != 30 && cfgTrailDurationSec != 60 && cfgTrailDurationSec != 120) cfgTrailDurationSec = 120;
  cfgScalePaging = preferences.getInt("scpaging", 1) != 0;
  cfgScaleMask = (uint16_t)preferences.getInt("scmask", (1 << RADII_COUNT) - 1) & ((1U << RADII_COUNT) - 1);
  if (cfgScaleMask == 0) cfgScaleMask = (1U << RADII_COUNT) - 1;
  cfgScaleAuto = preferences.getInt("scauto", 0) != 0;
  int scver = preferences.getInt("scver", 1);
  cfgSearchEnabled = preferences.getInt("srchon", 1) != 0;
  {
    int sm = preferences.getInt("srchmin", 1);
    cfgSearchMin = (sm >= 1 && sm <= 120) ? sm : 1;
  }
  scaleAutoActive = cfgScaleAuto && preferences.getInt("scautoact", 1) != 0;
  cfgCountScaleOn = preferences.getInt("cntscon", 1) != 0;
  {
    int cm = preferences.getInt("cntmax", 15);
    cfgCountMax = (cm >= 1 && cm <= 200) ? cm : 15;
  }
  cfgRandomAptOn = preferences.getInt("rndapt", 0) != 0;
  randomPaused = preferences.getInt("rndpaused", 0) != 0;   // домашний аэропорт выбран — после перезагрузки случайная смена остаётся остановленной
  {
    int rm = preferences.getInt("rndmin", 10);
    cfgRandomAptMin = (rm >= 1 && rm <= 1440) ? rm : 10;
  }
  for (int i = 0; i < RADII_COUNT; i++) {
    String k = "scdur" + String(i);
    int d = preferences.getInt(k.c_str(), 30);
    cfgScaleDur[i] = (d >= 3 && d <= 3600) ? d : 30;
  }
  if (cfgClockStyle < 0 || cfgClockStyle >= CLOCK_STYLE_COUNT) cfgClockStyle = 1;
  if (!(cfgClockMask & (1U << cfgClockStyle))) {
    for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
      if (cfgClockMask & (1U << i)) { cfgClockStyle = i; break; }
    }
  }
  // Версия 1.0.079: в список масштабов добавлен 400 км (индекс 6), 926 км переехал на индекс 7.
  bool scaleMigrated = false;
  if (scver < 2 && RADII_COUNT == 8) {
    scaleMigrated = true;
    if (cfgDefaultRadiusIndex == 6) cfgDefaultRadiusIndex = 7;
    bool had1000 = (cfgScaleMask & (1U << 6)) != 0;
    cfgScaleMask = (uint16_t)((cfgScaleMask & 0x3F) | (1U << 6) | (had1000 ? (1U << 7) : 0));
    int old1000 = cfgScaleDur[6];
    cfgScaleDur[6] = 30;
    cfgScaleDur[7] = old1000;
  }
  preferences.end();
  // Версия 2.1.27: однократно задаём рекомендованные FR24-источники и предел 500 NM.
  // Миграция применяется и к уже настроенным устройствам; далее настройки снова принадлежат пользователю.
  if (fr24ConfigVersion < 1) {
    cfgFr24WebEnabled = true;
    cfgFr24WebIntervalMs = 12000UL;
    cfgFr24sEnabled = true;
    cfgFr24sHost = "37.193.131.4";
    cfgFr24sPort = 8765;
    cfgFr24sPrimaryEnabled = true;
    cfgFr24sHost2 = "37.193.131.4";
    cfgFr24sPort2 = 8766;
    cfgFr24sEnabled2 = true;
    cfgFr24sHost3 = "";
    cfgFr24sPort3 = 8765;
    cfgFr24sEnabled3 = false;
    cfgFr24sIntervalMs = FR24_STANDARD_DEFAULT_INTERVAL_MS;
    cfgFr24RestTestEnabled = false;
    cfgFr24RestTestIntervalMs = 60000UL;
    if (cfgCustomRangeKm > RADAR_MAX_RANGE_KM) cfgCustomRangeKm = 0;
    preferences.begin("deskradar", false);
    preferences.putBool("fr24webon", cfgFr24WebEnabled);
    preferences.putInt("fr24webms", (int)cfgFr24WebIntervalMs);
    preferences.putInt("f24son", cfgFr24sEnabled ? 1 : 0);
    preferences.putString("f24shost", cfgFr24sHost);
    preferences.putInt("f24sport", cfgFr24sPort);
    preferences.putBool("f24s1on", cfgFr24sPrimaryEnabled);
    preferences.putString("f24sh2", cfgFr24sHost2);
    preferences.putInt("f24sp2", cfgFr24sPort2);
    preferences.putBool("f24s2on", cfgFr24sEnabled2);
    preferences.putString("f24sh3", cfgFr24sHost3);
    preferences.putInt("f24sp3", cfgFr24sPort3);
    preferences.putBool("f24s3on", cfgFr24sEnabled3);
    preferences.putInt("f24sms", (int)cfgFr24sIntervalMs);
    preferences.putBool("fr24rt_on", cfgFr24RestTestEnabled);
    preferences.putInt("fr24rt_ms", (int)cfgFr24RestTestIntervalMs);
    preferences.putInt("customkm", cfgCustomRangeKm);
    preferences.putInt("fr24cfgv", 1);
    preferences.end();
  }
  // Версия 2.1.25: однократно устанавливаем компактные подписи на новых и уже настроенных устройствах.
  // Включены только позывной, скорость и маршрут; тип самолёта включён отдельно.
  if (aircraftLabelsVersion < 2) {
    cfgLabelMask = 0x45;
    cfgShowAircraftType = true;
    cfgShowFlightNumber = false;
    cfgShowRegistration = false;
    cfgShowGroundLabel = false;
    cfgShowAgeLabel = false;
    preferences.begin("deskradar", false);
    preferences.putInt("lblmask", cfgLabelMask);
    preferences.putBool("showtype", cfgShowAircraftType);
    preferences.putBool("showfl", cfgShowFlightNumber);
    preferences.putBool("showreg", cfgShowRegistration);
    preferences.putBool("showgndlbl", cfgShowGroundLabel);
    preferences.putBool("showagelbl", cfgShowAgeLabel);
    preferences.putInt("lblver", 2);
    preferences.end();
  }
  if (scaleMigrated) {
    preferences.begin("deskradar", false);
    preferences.putInt("scver", 2);
    preferences.putInt("radius", cfgDefaultRadiusIndex);
    preferences.putInt("scmask", cfgScaleMask);
    preferences.putInt("scdur6", cfgScaleDur[6]);
    preferences.putInt("scdur7", cfgScaleDur[7]);
    preferences.end();
  }

  if (cfgCity.length() == 0) cfgCity = "Калининград";
  if (cfgOpenSkyIntervalMs < 10000UL || cfgOpenSkyIntervalMs > 3600000UL)
    cfgOpenSkyIntervalMs = OPENSKY_INTERVAL_MS;
  if (cfgDefaultRadiusIndex < 0 || cfgDefaultRadiusIndex >= RADII_COUNT)
    cfgDefaultRadiusIndex = RADAR_DEFAULT_RADIUS_INDEX;
  radiusIndex = cfgDefaultRadiusIndex;
  if (cfgUnits != 0 && cfgUnits != 1) cfgUnits = 0;
  if (cfgCustomRangeKm < 1 || cfgCustomRangeKm > RADAR_MAX_RANGE_KM) cfgCustomRangeKm = 0;
  if (cfgCustomRangeKm > 0) radiusIndex = RADII_COUNT;

  if (cfgAirportCode.length() == 0) {
    // Код не сохранён (настройки не пересохранялись с выбором аэропорта): ищем аэропорт по координатам центра.
    for (int i = 0; i < CAPITAL_AIRPORT_COUNT; i++) {
      if (fabs(CAPITAL_AIRPORTS[i].lat - cfgCenterLat) < 0.001 &&
          fabs(CAPITAL_AIRPORTS[i].lon - cfgCenterLon) < 0.001) {
        cfgAirportCode = airportCodeOf(CAPITAL_AIRPORTS[i].airport);
        break;
      }
    }
  }
  homeCenterLat = cfgCenterLat;
  homeCenterLon = cfgCenterLon;
  homeCity = cfgCity;
  homeAirportCode = cfgAirportCode;
}

String htmlEscape(String s) {
  s.replace("&", "&amp;"); s.replace("<", "&lt;"); s.replace(">", "&gt;");
  s.replace("\"", "&quot;"); s.replace("'", "&#39;");
  return s;
}

String sourceStatusText(bool enabled, int lastResult) {
  if (!enabled) return tr("выключен", "off");
  if (lastResult > 0) return tr("ок", "ok");
  if (lastResult == 0) return tr("нет ответа", "no response");
  return tr("ожидание", "waiting");
}

String sourceStatusItemHtml(const char* name, const char* color, bool enabled, int lastResult) {
  return String("<span style=\"color:") + color + ";font-weight:700;white-space:nowrap\">" + name +
         "</span><span style=\"color:#fff\">: " + sourceStatusText(enabled, lastResult) + "</span>";
}

String coloredSourcesHtml() {
  String h;
  h += sourceStatusItemHtml("OpenSky", "#43E58A", cfgOpenSkyEnabled, sourceLastResult[0]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("adsb.fi", "#35CFFF", cfgAdsbFiEnabled, sourceLastResult[1]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("airplanes.live", "#A9B2C0", cfgAirplanesEnabled, sourceLastResult[2]);
  h += "<span style=\"color:#fff\">, </span><br>";
  h += sourceStatusItemHtml("adsb.lol", "#FFC857", cfgAdsbLolEnabled, sourceLastResult[3]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("adsb.one", "#C792EA", cfgAdsbOneEnabled, sourceLastResult[4]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("Flightradar24", "#FF8A80", cfgFr24Enabled, sourceLastResult[5]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("FlyItalyADSB", "#7CFFB2", cfgFlyItalyEnabled, sourceLastResult[6]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("FR24 Standard API", "#FF6E6E", cfgFr24sEnabled, sourceLastResult[7]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("FR24 Live Feed", "#FFB86C", cfgFr24WebEnabled, sourceLastResult[8]);
  h += "<span style=\"color:#fff\">, </span>";
  h += sourceStatusItemHtml("fr24-rest-Test", "#FFD166", cfgFr24RestTestEnabled, fr24RestTestStats.lastResult);
  return h;
}

String currentSourceStatusText() {
  return String("OpenSky: ") + sourceStatusText(cfgOpenSkyEnabled, sourceLastResult[0]) + ", " +
         "adsb.fi: " + sourceStatusText(cfgAdsbFiEnabled, sourceLastResult[1]) + ", " +
         "airplanes.live: " + sourceStatusText(cfgAirplanesEnabled, sourceLastResult[2]) + ", " +
         "adsb.lol: " + sourceStatusText(cfgAdsbLolEnabled, sourceLastResult[3]) + ", " +
         "adsb.one: " + sourceStatusText(cfgAdsbOneEnabled, sourceLastResult[4]) + ", " +
         "Flightradar24: " + sourceStatusText(cfgFr24Enabled, sourceLastResult[5]) + ", " +
         "FlyItalyADSB: " + sourceStatusText(cfgFlyItalyEnabled, sourceLastResult[6]) + ", " +
         "FR24 Standard API: " + sourceStatusText(cfgFr24sEnabled, sourceLastResult[7]) + ", " +
         "FR24 Live Feed: " + sourceStatusText(cfgFr24WebEnabled, sourceLastResult[8]) + ", " +
         "fr24-rest-Test: " + sourceStatusText(cfgFr24RestTestEnabled, fr24RestTestStats.lastResult);
}

int sourceDiagIndexForTag(char tag) {
  switch (tag) {
    case 'O': return 0; case 'A': return 1; case 'P': return 2;
    case 'L': return 3; case 'N': return 4; case 'F': return 5; case 'V': return 6; case 'S': return 7; case 'W': return 8;
    default: return -1;
  }
}

bool sourceDiagIsEnabled(int i) {
  switch (i) {
    case 0: return cfgOpenSkyEnabled; case 1: return cfgAdsbFiEnabled;
    case 2: return cfgAirplanesEnabled; case 3: return cfgAdsbLolEnabled;
    case 4: return cfgAdsbOneEnabled; case 5: return cfgFr24Enabled;
    case 6: return cfgFlyItalyEnabled;
    case 7: return cfgFr24sEnabled; case 8: return cfgFr24WebEnabled;
    default: return false;
  }
}

const char* sourceDiagName(int i) {
  switch (i) {
    case 0: return "OpenSky"; case 1: return "adsb.fi"; case 2: return "airplanes.live";
    case 3: return "adsb.lol"; case 4: return "adsb.one"; case 5: return "Flightradar24"; case 6: return "FlyItalyADSB"; case 7: return "FR24 Standard API"; case 8: return "FR24 Live Feed";
    default: return "Unknown";
  }
}

void sourceDiagBegin(int i) {
  if (i < 0 || i >= SOURCE_DIAG_COUNT) return;
  sourceDiagLastAttemptAt[i] = millis();
  sourceDiagHttpCode[i] = 0;
  sourceDiagReceivedTotal[i] = 0;
  sourceDiagAccepted[i] = 0;
  sourceDiagCurrentFreshAge[i] = -1;
  sourceDiagLastError[i][0] = '\0';
}

void sourceDiagSeen(int i) {
  if (i >= 0 && i < SOURCE_DIAG_COUNT) sourceDiagReceivedTotal[i]++;
}

void sourceDiagAcceptedPosition(int i, double ageSeconds) {
  if (i < 0 || i >= SOURCE_DIAG_COUNT) return;
  sourceDiagAccepted[i]++;
  if (isfinite(ageSeconds) && ageSeconds >= 0 &&
      (sourceDiagCurrentFreshAge[i] < 0 || ageSeconds < sourceDiagCurrentFreshAge[i])) {
    sourceDiagCurrentFreshAge[i] = (float)ageSeconds;
  }
}

void sourceDiagSetHttpByTag(char tag, int code) {
  int i = sourceDiagIndexForTag(tag);
  if (i >= 0) sourceDiagHttpCode[i] = code;
}

void sourceDiagSetError(int i, const char* message) {
  if (i < 0 || i >= SOURCE_DIAG_COUNT) return;
  snprintf(sourceDiagLastError[i], sizeof(sourceDiagLastError[i]), "%s", message ? message : "");
}

void sourceDiagFinish(int i, bool ok) {
  if (i < 0 || i >= SOURCE_DIAG_COUNT) return;
  if (ok) {
    sourceDiagLastSuccessAt[i] = millis();
    sourceDiagLastFreshAge[i] = sourceDiagCurrentFreshAge[i];
    sourceDiagHttpCode[i] = 200;
  } else if (sourceDiagLastError[i][0] == '\0') {
    if (i == 0 && lastApiError.length()) {
      sourceDiagSetError(i, lastApiError.c_str());
    } else if (i == 5 && cfgFr24Token.length() == 0) {
      sourceDiagSetError(i, "API token не задан");
    } else if (i == 6 && cfgFlyItalyKey.length() == 0) {
      sourceDiagSetError(i, "API-ключ не задан");
    } else if (sourceDiagHttpCode[i] > 0) {
      char msg[48]; snprintf(msg, sizeof(msg), "HTTP %d", sourceDiagHttpCode[i]); sourceDiagSetError(i, msg);
    } else if (sourceDiagHttpCode[i] < 0) {
      char msg[64]; snprintf(msg, sizeof(msg), "Ошибка соединения (%d)", sourceDiagHttpCode[i]); sourceDiagSetError(i, msg);
    } else {
      sourceDiagSetError(i, "Нет свежих данных, тайм-аут или ошибка разбора");
    }
  }
}

// "Шереметьево (SVO)" -> "SVO"
String airportCodeOf(const char* airport) {
  String s(airport);
  int l = s.indexOf('(');
  int r = s.indexOf(')');
  if (l >= 0 && r > l) return s.substring(l + 1, r);
  return "";
}

// Ссылка-переключатель языка: флаг и сокращение, активный язык выделен.
String langLink(int code, const char* label) {
  return String("<a class=\"lang") + (cfgLang == code ? " on" : "") +
         "\" href=\"/lang?l=" + (code == 1 ? "en" : "ru") + "\">" + label + "</a>";
}

// Потоковая выдача: при stream=true страница уходит клиенту частями, чтобы не собирать ~50 КБ одной строкой
// (при малой свободной памяти строка не росла, и конец страницы — масштаб и «Сохранить» — терялся).
static void flushPart(String& html, bool stream) {
  if (!stream || html.length() == 0) return;
  server.sendContent(html);
  html = "";
}

// Отправка страницы частями: builder сам вызывает flushPart() между блоками.
static void logHeap(const char* tag) {
  Serial.printf("[heap] %s: free=%u, max_alloc=%u, min_free=%u\n", tag,
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap(), (unsigned)ESP.getMinFreeHeap());
}

static void sendPageStreamed(void (*builder)()) {   // без шаблона: совместимо с автогенерацией прототипов Arduino
  logHeap("page start");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  builder();
  logHeap("page built");
  server.sendContent("");
}

String makePage(bool stream = false) {
  String html = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
                "\"><head><meta charset=\"utf-8\">"
                "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                "<title>Flight Radar-D &amp; Clock — " + tr("настройки", "settings") + "</title>";
  html += R"CSS(<style>
:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}
main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}
p{color:#b4d6c8;line-height:1.45}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}
label{display:block;margin:13px 0 6px;color:#bdebd6}input,select{width:100%;padding:12px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white;font-size:16px}
button{width:100%;margin-top:18px;padding:14px;border:0;border-radius:10px;background:#ff9b32;color:#1b1206;font-weight:800;font-size:17px}
.small{font-size:13px;color:#9dbdaf}.status{padding:12px;border-radius:10px;background:#07160f;border:1px solid #285541;overflow-wrap:anywhere}
 .topbar{display:flex;justify-content:space-between;align-items:flex-start;gap:12px;flex-wrap:wrap;margin:2px 0 12px}.nethead{font-size:14px;font-weight:800;letter-spacing:.02em;color:#e5fff5}.netip{font-size:15px;margin-top:6px;color:#35cfff;font-weight:800;overflow-wrap:anywhere}
.langs{display:flex;gap:8px;justify-content:flex-end;margin-top:0;flex-shrink:0}.lang{padding:6px 12px;border:1px solid #477b63;border-radius:8px;color:#bdebd6;text-decoration:none;font-size:14px}.lang.on{background:#285541;color:#fff}
.btn{display:block;text-align:center;padding:13px;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700}.row2{display:flex;gap:10px}.row2 .btn{flex:1}.source-line{font-size:12px;line-height:1.8;white-space:normal;overflow-x:visible;overflow-wrap:normal}@media(max-width:420px){.source-line{font-size:10px}}@media(max-width:360px){.source-line{font-size:8.5px}}
</style></head><body><main>)CSS";
  flushPart(html, stream);

  bool showHomeNetwork = !apMode && WiFi.status() == WL_CONNECTED;
  String currentNetworkIp = showHomeNetwork ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
  html += "<div class=\"topbar\"><div class=\"nethead\"><div>" +
          (showHomeNetwork ? tr("РЕЖИМ: ДОМАШНИЙ WI-FI", "MODE: HOME WI-FI") : tr("РЕЖИМ: ТОЧКА ДОСТУПА RADAR", "MODE: RADAR ACCESS POINT")) +
          "</div><div class=\"netip\">IP: " + htmlEscape(currentNetworkIp) + "</div></div><div class=\"langs\">" +
          langLink(0, "🇷🇺 RU") + langLink(1, "🇬🇧 EN") + "</div></div>";
  html += "<h1>Flight Radar-D &amp; Clock</h1><p>" + tr("Прошивка ", "Firmware ") + String(FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION) +
          tr(". Настройки радара. После сохранения устройство перезапустится.",
             ". Radar settings. The device restarts after saving.") + "</p>";

  // Домашний Wi-Fi — первым пунктом. Форма открывается здесь и закрывается после карточки «Радар».
  html += "<form method=\"POST\" action=\"/save\"><div class=\"card\"><h2>" + tr("Домашний Wi-Fi", "Home Wi-Fi") + "</h2>"
          "<label>" + tr("Имя сети (SSID)", "Network name (SSID)") + "</label><input name=\"ssid\" autocomplete=\"off\" value=\"" + htmlEscape(cfgWifiSsid) + "\">"
          "<button type=\"button\" class=\"btn\" id=\"wifiScanBtn\" onclick=\"scanWifi()\">" + tr("Поиск сетей", "Scan networks") + "</button>"
          "<p class=\"small\">" + tr("Выберите сеть из списка — её имя подставится в поле. Для другой сети введите её пароль ниже. Имя можно ввести и вручную.",
                                     "Pick a network from the list to fill in its name. For another network, enter its password below. You can also type the name manually.") + "</p>"
          "<div id=\"wifiList\"></div>"
          "<style>.wifi-row{display:flex;align-items:center;gap:10px;margin-top:8px;padding:10px 12px;border:1px solid #477b63;border-radius:9px;background:#06150f;cursor:pointer}"
          ".wifi-row:hover{border-color:#35cfff}.wifi-name{flex:1;min-width:0;overflow-wrap:anywhere}.wifi-lock{font-size:13px}"
          ".wifi-bar{flex:0 0 64px;height:8px;border-radius:4px;background:#183d2e;overflow:hidden}.wifi-bar i{display:block;height:100%;background:#35cfff}"
          ".wifi-dbm{font-size:13px;color:#9dbdaf;min-width:62px;text-align:right}.wifi-note{margin-top:8px}</style>"
          "<label>" + tr("Пароль Wi-Fi", "Wi-Fi password") + "</label><input name=\"wpass\" type=\"password\" autocomplete=\"new-password\" placeholder=\"" +
          tr("Оставьте пустым, если сеть открытая", "Leave empty if the network is open") + "\">"
          "<p class=\"small\">" + tr("Чтобы заменить пароль, введите новый. Если оставить поле пустым, текущий пароль сохраняется.",
                                       "To change the password, enter a new one. An empty field keeps the current password.") + "</p>"
          "<button type=\"submit\">" + tr("Сохранить", "Save") + "</button></div>";
  html += "<script>const WT={scanning:'" + tr("Идёт поиск сетей…", "Searching for networks…") +
          "',none:'" + tr("Сети не найдены. Попробуйте ещё раз или введите имя вручную.", "No networks found. Try again or type the name manually.") +
          "',error:'" + tr("Не удалось выполнить поиск. Попробуйте ещё раз.", "Search failed. Please try again.") + "'};</script>";
  html += R"JS(<script>
function scanWifi(){
  const b=document.getElementById('wifiScanBtn');const box=document.getElementById('wifiList');
  b.disabled=true;box.textContent=WT.scanning;
  fetch('/api/wifi/scan',{cache:'no-store'}).then(r=>{if(!r.ok)throw new Error('HTTP '+r.status);return r.json();}).then(d=>{
    b.disabled=false;box.replaceChildren();
    if(d.error||!d.networks||d.networks.length===0){box.textContent=d.error?WT.error:WT.none;return;}
    const input=document.querySelector('input[name=ssid]');const pass=document.querySelector('input[name=wpass]');
    for(const n of d.networks){
      const row=document.createElement('div');row.className='wifi-row';
      const name=document.createElement('span');name.className='wifi-name';name.textContent=n.ssid;
      const lock=document.createElement('span');lock.className='wifi-lock';lock.textContent=n.secure?'🔒':'';
      const bar=document.createElement('span');bar.className='wifi-bar';
      const fill=document.createElement('i');fill.style.width=Math.max(5,Math.min(100,(n.rssi+100)*2))+'%';bar.append(fill);
      const dbm=document.createElement('span');dbm.className='wifi-dbm';dbm.textContent=n.rssi+' dBm';
      row.append(name,lock,bar,dbm);
      row.addEventListener('click',()=>{input.value=n.ssid;pass.focus();});
      box.append(row);
    }
  }).catch(()=>{b.disabled=false;box.textContent=WT.error;});
}
</script>)JS";
  flushPart(html, stream);

  html += "<div class=\"card\"><h2>" + tr("Часы", "Clock") + "</h2><div class=\"status\">" + tr("Сейчас: ", "Now: ") +
          (clockMode ? tr("часы", "clock") : tr("радар", "radar")) + "</div>"
          "<div class=\"row2\"><a class=\"btn\" href=\"/mode?m=1\">" + tr("Включить часы", "Turn on clock") + "</a>"
          "<a class=\"btn\" href=\"/mode?m=0\">" + tr("Включить радар", "Turn on radar") + "</a></div>"
          "<a class=\"btn\" href=\"/clock\">" + tr("Настройки часов →", "Clock settings →") + "</a></div>";
  html += "<div class=\"card\"><h2>" + tr("Источники данных", "Data sources") + "</h2>"
          "<div class=\"status source-line\">" + coloredSourcesHtml() + "</div>"
          "<a class=\"btn\" href=\"/sources\">" + tr("Настройки источников →", "Data source settings →") + "</a></div>";
  html += "<div class=\"card\"><h2>" + tr("Самолёты поблизости", "Nearby aircraft") + "</h2>"
          "<p>" + tr("Список ближайших бортов, подробности и выделение выбранного самолёта на дисплее.", "Browse nearby aircraft, inspect flight details, and highlight a selected aircraft on the display.") + "</p>"
          "<a class=\"btn\" href=\"/aircraft\">" + tr("Список самолётов →", "Aircraft list →") + "</a></div>";
  html += "<div class=\"card\"><h2>" + tr("Масштабы радара", "Radar scales") + "</h2>"
          "<a class=\"btn\" href=\"/scales\">" + tr("Листание масштабов кнопкой →", "Scale paging by button →") + "</a></div>";
  html += "<div class=\"card\"><h2>" + tr("Инструкция", "Instructions") + "</h2>"
          "<p>" + tr("Настройка и работа устройства. Инструкция записана в прошивку и открывается без интернета.", "Setup and operation. The guide is stored in the firmware and opens without internet.") + "</p>"
          "<a class=\"btn\" href=\"/instruction\">" + tr("Открыть инструкцию →", "Open instructions →") + "</a></div>";
  html += "<div class=\"card\"><h2>" + tr("Конфигурация устройства", "Device configuration") + "</h2>"
          "<p>" + tr("Сохранение, загрузка конфигурации и сброс настроек.", "Backup, restore, and reset settings.") + "</p>"
          "<a class=\"btn\" href=\"/system\">" + tr("Открыть конфигурацию →", "Open device configuration →") + "</a></div>";

  flushPart(html, stream);
  html += "<div class=\"card\"><h2>" + tr("Радар", "Radar") + "</h2>"
          "<label>" + tr("Столица и аэропорт", "Capital and airport") + "</label><select id=\"airportPreset\" onchange=\"chooseAirport()\"><option value=\"\">" +
          tr("Пользовательские координаты", "Custom coordinates") + "</option>";
  for (int i = 0; i < CAPITAL_AIRPORT_COUNT; i++) {
    const CapitalAirport &a = CAPITAL_AIRPORTS[i];
    if (stream && (i % 12) == 0) flushPart(html, stream);
    html += "<option value=\"" + String(i) + "\" data-city=\"" + htmlEscape(a.city) +
            "\" data-lat=\"" + String(a.lat, 6) + "\" data-lon=\"" + String(a.lon, 6) +
            "\" data-apt=\"" + htmlEscape(airportCodeOf(a.airport)) + "\">" +
            String(i + 1) + ". " + htmlEscape(tr(a.city, a.cityEn)) + " — " + htmlEscape(tr(a.airport, a.airportEn)) + "</option>";
  }
  html += "</select><p class=\"small\">" + tr("Выберите аэропорт столицы — название и координаты центра заполнятся автоматически. Можно оставить ручные координаты.",
                                              "Choose a capital airport — the name and center coordinates fill in automatically. You can keep manual coordinates.") + "</p>"
          "<input type=\"hidden\" id=\"apt\" name=\"apt\" value=\"" + htmlEscape(inRandomAirport ? homeAirportCode : cfgAirportCode) + "\">"
          "<label>" + tr("Название города на экране", "City name on screen") + "</label><input id=\"city\" name=\"city\" maxlength=\"24\" value=\"" + htmlEscape(inRandomAirport ? homeCity : cfgCity) + "\">"
          "<label>" + tr("Широта центра", "Center latitude") + "</label><input id=\"lat\" name=\"lat\" type=\"number\" step=\"0.000001\" min=\"-90\" max=\"90\" required value=\"" + String(inRandomAirport ? homeCenterLat : cfgCenterLat, 6) + "\">"
          "<label>" + tr("Долгота центра", "Center longitude") + "</label><input id=\"lon\" name=\"lon\" type=\"number\" step=\"0.000001\" min=\"-180\" max=\"180\" required value=\"" + String(inRandomAirport ? homeCenterLon : cfgCenterLon, 6) + "\">"
          "<label>" + tr("Единицы масштаба", "Scale units") + "</label><select name=\"units\"><option value=\"0\"" + String(cfgUnits == 0 ? " selected" : "") + ">" +
          tr("километры (км)", "kilometres (km)") + "</option><option value=\"1\"" + String(cfgUnits == 1 ? " selected" : "") + ">" +
          tr("мили (mi)", "miles (mi)") + "</option></select>"
          "<label>" + tr("Свой масштаб (пусто — выбрать из списка)", "Custom scale (empty — choose from list)") + "</label><input name=\"custom\" type=\"number\" step=\"0.1\" min=\"0.1\" max=\"" + String(cfgUnits == 1 ? RADAR_MAX_RANGE_KM / 1.609344 : RADAR_MAX_RANGE_KM, 1) + "\" value=\"" +
          (cfgCustomRangeKm > 0 ? String(cfgUnits == 1 ? cfgCustomRangeKm / 1.609344 : (double)cfgCustomRangeKm, 1) : String("")) + "\">"
          "<label>" + tr("Масштаб при запуске", "Startup scale") + "</label><select name=\"radius\" onchange=\"chooseRadius()\">";
  flushPart(html, stream);
  for (int i = 0; i < RADII_COUNT; i++) {
    html += "<option value=\"" + String(i) + "\" data-km=\"" + String(RADII_KM[i]) + "\"" + String(i == cfgDefaultRadiusIndex ? " selected" : "") + ">" + rangeText(RADII_KM[i]) + "</option>";
  }
  html += "</select><button type=\"submit\">" + tr("Сохранить настройки", "Save settings") + "</button></div></form>";
  html += "<p class=\"small\">" + tr("Аварийная точка RADAR: SSID <b>RADAR</b>, пароль <b>", "Emergency RADAR access point: SSID <b>RADAR</b>, password <b>") +
          String(effectiveRadarApPassword()) + "</b>, " + tr("адрес <b>http://192.168.4.1</b>. Точка работает 10 минут, если подключена домашняя сеть.", "address <b>http://192.168.4.1</b>. The access point works for 10 minutes when the home network is connected.") + "</p>";
  html += "<p class=\"small\"><a href=\"https://t.me/FLIGHT_RADAR_D_CLOCK\" target=\"_blank\" rel=\"noopener\">https://t.me/FLIGHT_RADAR_D_CLOCK</a></p>";
  html += R"JS(<script>function chooseRadius(){const r=document.querySelector('select[name=radius]');const u=document.querySelector('select[name=units]');const km=+r.options[r.selectedIndex].dataset.km;const v=u.value==='1'?km/1.609344:km;document.querySelector('input[name=custom]').value=(Math.round(v*10)/10).toString();}function chooseAirport(){const s=document.getElementById('airportPreset');const o=s.options[s.selectedIndex];if(!o||!o.dataset.city){document.getElementById('apt').value='';return;}document.getElementById('city').value=o.dataset.city;document.getElementById('lat').value=o.dataset.lat;document.getElementById('lon').value=o.dataset.lon;document.getElementById('apt').value=o.dataset.apt||'';}</script>
</main></body></html>)JS";
  flushPart(html, stream);
  return html;
}

// Страница настроек часов (отдельный подпункт)
String clockStyleName(int s) {
  if (s == 0) return tr("1 — минимал", "1 — minimal");
  if (s == 1) return tr("2 — радар", "2 — radar");
  if (s == 2) return tr("3 — тёплый", "3 — warm");
  if (s == 3) return tr("4 — авиагоризонт", "4 — artificial horizon");
  if (s == 4) return tr("5 — высотомер самолёта", "5 — aircraft altimeter");
  if (s == 5) return tr("6 — гирокомпас", "6 — heading indicator");
  if (s == 6) return tr("7 — бортовой хронограф", "7 — aircraft chronograph");
  if (s == 8) return tr("9 — глиссада ILS", "9 — ILS glideslope");
  if (s == 9) return tr("10 — транспондер (squawk)", "10 — transponder (squawk)");
  if (s == 10) return tr("11 — TERRAIN", "11 — TERRAIN");
  if (s == 11) return tr("12 — погода: ветер", "12 — weather: wind");
  if (s == 12) return tr("13 — погода: метео", "13 — weather: METAR");
  if (s == 13) return tr("14 — метеостанция", "14 — weather station");
  return tr("8 — ночной прибор", "8 — night instrument");
}

String minToHm(int m) {
  char b[6];
  snprintf(b, sizeof b, "%02d:%02d", m / 60, m % 60);
  return String(b);
}

int hmToMin(const String& s) {
  int c = s.indexOf(':');
  if (c <= 0) return -1;
  int h = s.substring(0, c).toInt();
  int m = s.substring(c + 1).toInt();
  if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
  return h * 60 + m;
}

String makeClockPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
             "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
             "<title>Flight Radar-D &amp; Clock — " + tr("часы", "clock") + "</title>";
  h += R"CSS(<style>
:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}
main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;margin:4px 0 8px}
p{color:#b4d6c8;line-height:1.45}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}
label{display:block;margin:13px 0 6px;color:#bdebd6}input,select{width:100%;padding:12px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white;font-size:16px}
button{width:100%;margin-top:18px;padding:14px;border:0;border-radius:10px;background:#ff9b32;color:#1b1206;font-weight:800;font-size:17px}
.small{font-size:13px;color:#9dbdaf}.source-line{font-size:12px;white-space:normal;overflow-x:visible;overflow-wrap:normal;line-height:1.8}@media(max-width:420px){.source-line{font-size:10px}}@media(max-width:360px){.source-line{font-size:8.5px}}.langs{display:flex;gap:8px;justify-content:flex-end;margin-top:6px}
.lang{padding:6px 12px;border:1px solid #477b63;border-radius:8px;color:#bdebd6;text-decoration:none;font-size:14px}.lang.on{background:#285541;color:#fff}
.btn{display:block;text-align:center;padding:13px;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700}
.opt{display:flex;flex-wrap:wrap;align-items:center;gap:10px;margin:10px 0;padding:12px;border:1px solid #477b63;border-radius:10px;cursor:pointer;color:#e5fff5}
.opt input{width:auto;margin:0}.opt input[type=radio]{accent-color:#ff9b32}.ck{display:flex;align-items:center;gap:10px;margin:13px 0}.ck input{width:auto}
</style></head><body><main>)CSS";
  h += "<div class=\"langs\">" + langLink(0, "🇷🇺 RU") + langLink(1, "🇬🇧 EN") + "</div>";
  h += "<a class=\"btn\" href=\"/\">" + tr("← Назад к радару", "← Back to radar") + "</a>";
  h += "<h1>" + tr("Настройки часов", "Clock settings") + "</h1>";
  h += "<p class=\"small\">" + tr("Прошивка ", "Firmware ") + String(FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION) + "</p>";

  flushPart(h, stream);
  h += "<form method=\"POST\" action=\"/clocksave\"><div class=\"card\"><h2>" +
       tr("Стили часов для переключения кнопкой", "Clock styles cycled by button") + "</h2>";
  h += "<p class=\"small\">" + tr("Отметьте стили, между которыми будет переключать короткое нажатие кнопки. Удержание 3 секунды переключает часы и радар.",
                                      "Select the styles cycled by a short button press. Hold for 3 seconds to switch between clock and radar.") + "</p>";
  h += "<p class=\"small\">" + tr("Выберите стиль кружком для немедленного включения; галочки задают список для переключения кнопкой и показа по кругу.", "Select a style with the radio button to activate it now; checkboxes define styles cycled by the button and in the loop.") + "</p>";
  h += "<label class=\"ck\"><input type=\"checkbox\" name=\"clockauto\" value=\"1\"" + String(cfgClockAuto ? " checked" : "") + "> " +
       tr("Показывать отмеченные стили по кругу", "Show the checked styles in a loop") + "</label>";
  h += "<p class=\"small\">" + tr("Справа от каждого стиля — сколько секунд он показывается (от 3 до 3600). Кнопкой при этом листаются отмеченные стили и пункт «АВТО»: при выборе «АВТО» показывается экран с приборами, а через пару секунд запускается показ по кругу.", "To the right of each style: how many seconds it is shown (3 to 3600). The button then pages through the checked styles and an AUTO item: while AUTO is selected a screen with instruments is shown, and the loop starts after a moment.") + "</p>";
  for (int st = 0; st < CLOCK_STYLE_COUNT; st++) {
    h += "<label class=\"opt\"><input type=\"radio\" name=\"selectedStyle\" value=\"" + String(st) + "\"" +
         String(cfgClockStyle == st ? " checked" : "") + "> " + clockStyleName(st) +
         "<input type=\"checkbox\" name=\"style" + String(st) + "\" value=\"1\"" +
         String((cfgClockMask & (1U << st)) ? " checked" : "") + ">"
         "<span class=\"small\" style=\"margin-left:auto\">" + tr("показ, с", "show, s") + "</span>"
         "<input type=\"number\" name=\"dur" + String(st) + "\" min=\"3\" max=\"3600\" value=\"" + String(cfgClockDur[st]) +
         "\" style=\"width:78px\"></label>";
  }
  h += "<button type=\"submit\" name=\"applyclock\" value=\"1\">" + tr("Включить часы", "Turn on clock") + "</button>";
  h += "<p class=\"small\">" + tr("Нужно отметить хотя бы один стиль. Если отмечен один стиль, короткое нажатие его не меняет. Выбор сохраняется после перезагрузки.",
                                      "Select at least one style. If only one is selected, a short press keeps it unchanged. The selection persists after reboot.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Время и пояс", "Time and zone") + "</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"autosync\" value=\"1\"" + String(cfgAutoSync ? " checked" : "") + "> " +
       tr("Время и часовой пояс — из браузера", "Time and time zone — from this browser") + "</label>"
       "<label>" + tr("Часовой пояс (часы от UTC, если не из браузера)", "Time zone (hours from UTC, if not from browser)") + "</label>"
       "<input name=\"tzh\" type=\"number\" step=\"0.25\" min=\"-12\" max=\"14\" value=\"" + String(cfgTzMin / 60.0, 2) + "\">"
       "<input type=\"hidden\" id=\"btz\" name=\"btz\" value=\"\"><input type=\"hidden\" id=\"bts\" name=\"bts\" value=\"\">"
       "<button type=\"submit\" id=\"syncBrowserBtn\" formaction=\"/clocksync\" formmethod=\"POST\" formnovalidate>" + tr("Синхронизировать с браузером", "Sync with browser") + "</button>"
       "<p class=\"small\">" + tr("Кнопка устанавливает текущее время и часовой пояс этого телефона или компьютера без сохранения остальных полей формы.", "This button sets the current time and timezone from this phone or computer without saving the other form fields.") + "</p>"
       "<label>" + tr("Сервер времени NTP", "NTP time server") + "</label>"
       "<input name=\"ntpserver\" type=\"text\" maxlength=\"127\" value=\"" + cfgNtpServer + "\" placeholder=\"pool.ntp.org\">"
       "<p class=\"small\">" + tr("Статус времени: ", "Time status: ") +
       String((clockTimeSynced && time(nullptr) > 1700000000) ? tr("синхронизировано", "synchronized") : (WiFi.status() == WL_CONNECTED ? tr("ожидание синхронизации", "waiting for synchronization") : tr("нет Wi-Fi, NTP недоступен", "no Wi-Fi, NTP unavailable"))) + "</p>"
       "<a class=\"btn\" href=\"/clockntpreset\">" + tr("Сбросить сервер времени", "Reset time server") + "</a>"
       "<label>" + tr("Что показывать при запуске", "What to show at startup") + "</label><select name=\"mode\">"
       "<option value=\"0\"" + String(cfgStartMode == 0 ? " selected" : "") + ">" + tr("Радар", "Radar") + "</option>"
       "<option value=\"1\"" + String(cfgStartMode == 1 ? " selected" : "") + ">" + tr("Часы", "Clock") + "</option></select>"
       "<p class=\"small\">" + tr("Время и пояс сохраняются при нажатии «Сохранить».", "Time and zone are saved when you press Save.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Симуляция приборов", "Instrument simulation") + "</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"hormove\" value=\"1\"" + String(cfgHorizonMotion ? " checked" : "") + "> " + tr("Плавное движение авиагоризонта", "Smooth artificial-horizon motion") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"gyromove\" value=\"1\"" + String(cfgGyroMotion ? " checked" : "") + "> " + tr("Вращение шкалы гирокомпаса", "Rotate gyrocompass scale") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"ilsmove\" value=\"1\"" + String(cfgIlsMove ? " checked" : "") + "> " + tr("Движение глиссады (ILS)", "Glide slope (ILS) motion") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"terrmove\" value=\"1\"" + String(cfgTerrainMove ? " checked" : "") + "> " + tr("Движение рельефа (TERRAIN)", "Terrain (TERRAIN) motion") + "</label>"
       "<p class=\"small\">" + tr("Отключите симуляцию, чтобы наблюдать неподвижные приборы. Настройки сохраняются.", "Disable simulation to view static instruments. Settings are saved.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Ночной режим экрана", "Night screen mode") + "</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"noclk\" value=\"1\"" + String(cfgNightOffClock ? " checked" : "") + "> " + tr("Ночью выключать экран в часах", "Turn screen off at night in clock mode") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"norad\" value=\"1\"" + String(cfgNightOffRadar ? " checked" : "") + "> " + tr("Ночью выключать экран в радаре", "Turn screen off at night in radar mode") + "</label>"
       "<label>" + tr("Ночь начинается в", "Night starts at") + "</label><input type=\"time\" name=\"brnst\" value=\"" + minToHm(cfgNightStartMin) + "\">"
       "<label>" + tr("День начинается в", "Day starts at") + "</label><input type=\"time\" name=\"brdst\" value=\"" + minToHm(cfgDayStartMin) + "\">"
       "<p class=\"small\">" + tr("Ночью экран гаснет, днём включается снова. Нажатие кнопки ночью включает экран на 15 секунд, потом он гаснет снова. Нужно время прибора: синхронизация NTP или браузера.", "The screen turns off at night and on again in the day. A button press at night turns the screen on for 15 seconds, then it turns off again. Needs device time: NTP or browser sync.") + "</p></div>";
  h += "<button type=\"submit\">" + tr("Сохранить", "Save") + "</button></form>";
  h += R"JS(<script>
function updateBrowserTimeFields(){document.getElementById('btz').value=String(-new Date().getTimezoneOffset());document.getElementById('bts').value=String(Math.floor(Date.now()/1000));}
updateBrowserTimeFields();document.querySelector('form').addEventListener('submit',updateBrowserTimeFields);
</script>)JS";
  h += "</main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

void drawClockStatic(bool clearScreen = true);
void updateClock();
void applySourcesChanged(bool credsChanged);
void clearAircraftTrails();
void recordAircraftTrails();
void toggleClockMode();
void drawRadarGrid(bool full);
void drawHeaderFooter(int count);
void drawAircraft();
void drawRadarScreen(bool full);
void releaseRadarBandSprite();
void drawRandomAptScreen(bool home);
void drawScaleAutoScreen();

void handleClockPage() { sendPageStreamed([]() { makeClockPage(true); }); }

void handleClockNtpReset() {
  cfgNtpServer = "pool.ntp.org";
  preferences.begin("deskradar", false);
  preferences.putString("ntpserver", cfgNtpServer);
  preferences.end();
  if (WiFi.status() == WL_CONNECTED) configTime(cfgTzMin * 60L, 0, cfgNtpServer.c_str(), "time.nist.gov");
  server.sendHeader("Location", "/clock");
  server.send(303, "text/plain; charset=utf-8", "");
}

void handleClockBrowserSync() {
  if (!server.hasArg("bts") || !server.hasArg("btz")) {
    server.send(400, "text/plain; charset=utf-8", tr("Браузер не передал время. Откройте страницу настроек часов заново.", "The browser did not provide the time. Reopen the clock settings page."));
    return;
  }
  const double epochValue = server.arg("bts").toDouble();
  const int tzMin = server.arg("btz").toInt();
  if (epochValue < 1700000000.0 || epochValue > 4102444800.0 || tzMin < -720 || tzMin > 840) {
    server.send(400, "text/plain; charset=utf-8", tr("Получены некорректные дата, время или часовой пояс браузера.", "Invalid date, time, or browser timezone received."));
    return;
  }

  cfgTzMin = tzMin;
  applyLocalTimezone();
  struct timeval tv;
  tv.tv_sec = (time_t)epochValue;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  clockTimeSynced = true;

  preferences.begin("deskradar", false);
  preferences.putInt("tzmin", cfgTzMin);
  preferences.end();

  // Keep NTP enabled for future corrections when the home Wi-Fi is connected.
  if (WiFi.status() == WL_CONNECTED) {
    configTime(cfgTzMin * 60L, 0, cfgNtpServer.c_str(), "time.nist.gov");
  }
  if (clockMode) { drawClockStatic(); updateClock(); }
  server.sendHeader("Location", "/clock");
  server.send(303, "text/plain; charset=utf-8", "");
}

void handleClockSave() {
  uint16_t newClockMask = 0;
  for (int st = 0; st < CLOCK_STYLE_COUNT; st++) {
    if (server.hasArg("style" + String(st))) newClockMask |= (uint16_t)(1U << st);
  }
  int st = cfgClockStyle;
  if (server.hasArg("applyclock") && server.hasArg("selectedStyle")) {
    int requestedStyle = server.arg("selectedStyle").toInt();
    if (requestedStyle >= 0 && requestedStyle < CLOCK_STYLE_COUNT) {
      st = requestedStyle;
      newClockMask |= (uint16_t)(1U << st);
    }
  }
  if (newClockMask == 0) {
    server.send(400, "text/html; charset=utf-8",
                "<meta charset=\"utf-8\"><p>Отметьте хотя бы один стиль часов.</p><a href=\"/clock\">Назад</a>");
    return;
  }
  if (!(newClockMask & (1U << st))) {
    for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
      if (newClockMask & (1U << i)) { st = i; break; }
    }
  }
  bool autoSync = server.hasArg("autosync");
  int tzMin = cfgTzMin;
  if (autoSync && server.arg("btz").length() > 0) {
    int b = server.arg("btz").toInt();
    if (b >= -720 && b <= 840) tzMin = b;
  } else if (server.hasArg("tzh")) {
    double h = server.arg("tzh").toDouble();
    if (h < -12 || h > 14) {
      server.send(400, "text/plain; charset=utf-8", tr("Часовой пояс: от -12 до +14.", "Time zone: from -12 to +14."));
      return;
    }
    tzMin = (int)lround(h * 60.0);
  }
  String ntpServer = server.hasArg("ntpserver") ? server.arg("ntpserver") : cfgNtpServer;
  ntpServer.trim();
  if (ntpServer.length() == 0) ntpServer = "pool.ntp.org";
  if (ntpServer.length() > 127 || ntpServer.indexOf(' ') >= 0 || ntpServer.indexOf('/') >= 0) {
    server.send(400, "text/plain; charset=utf-8", tr("Укажите имя NTP-сервера без пробелов и путей.", "Enter an NTP hostname without spaces or paths."));
    return;
  }
  int startMode = (server.arg("mode").toInt() == 1) ? 1 : 0;
  bool horizonMotion = server.hasArg("hormove");
  bool gyroMotion = server.hasArg("gyromove");
  bool ilsMotion = server.hasArg("ilsmove");
  bool terrMotion = server.hasArg("terrmove");
  if (autoSync && server.arg("bts").length() > 0) {
    struct timeval tv;
    tv.tv_sec = (time_t)server.arg("bts").toDouble();
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
    clockTimeSynced = true;
  }
  bool clockAuto = server.hasArg("clockauto");
  int durs[CLOCK_STYLE_COUNT];
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    durs[i] = cfgClockDur[i];
    if (server.hasArg("dur" + String(i))) {
      int v = server.arg("dur" + String(i)).toInt();
      if (v >= 3 && v <= 3600) durs[i] = v;
    }
  }
  bool noClk = server.hasArg("noclk");
  bool noRad = server.hasArg("norad");
  int nSt = server.hasArg("brnst") ? hmToMin(server.arg("brnst")) : -1;
  if (nSt < 0) nSt = cfgNightStartMin;
  int dSt = server.hasArg("brdst") ? hmToMin(server.arg("brdst")) : -1;
  if (dSt < 0) dSt = cfgDayStartMin;
  preferences.begin("deskradar", false);
  preferences.putInt("clockauto", clockAuto ? 1 : 0);
  preferences.putInt("clockautoact", clockAuto ? 1 : 0);
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    String k = "cdur" + String(i);
    preferences.putInt(k.c_str(), durs[i]);
  }
  preferences.putInt("clockstyle", st);
  preferences.putInt("clockmask", newClockMask);
  preferences.putInt("tzmin", tzMin);
  preferences.putInt("autosync", autoSync ? 1 : 0);
  preferences.putString("ntpserver", ntpServer);
  preferences.putInt("mode", startMode);
  preferences.putInt("hormove", horizonMotion ? 1 : 0);
  preferences.putInt("gyromove", gyroMotion ? 1 : 0);
  preferences.putInt("ilsmove", ilsMotion ? 1 : 0);
  preferences.putInt("terrmove", terrMotion ? 1 : 0);
  preferences.putInt("noclk", noClk ? 1 : 0);
  preferences.putInt("norad", noRad ? 1 : 0);
  preferences.putInt("brnst", nSt);
  preferences.putInt("brdst", dSt);
  preferences.end();
  cfgClockStyle = st;
  cfgClockMask = newClockMask;
  cfgNightOffClock = noClk;
  cfgNightOffRadar = noRad;
  cfgNightStartMin = nSt;
  cfgDayStartMin = dSt;
  cfgTzMin = tzMin;
  applyLocalTimezone();
  cfgAutoSync = autoSync;
  cfgNtpServer = ntpServer;
  cfgStartMode = startMode;
  cfgHorizonMotion = horizonMotion;
  cfgGyroMotion = gyroMotion;
  cfgIlsMove = ilsMotion;
  cfgTerrainMove = terrMotion;
  cfgClockAuto = clockAuto;
  clockAutoActive = clockAuto;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) cfgClockDur[i] = durs[i];
  if (WiFi.status() == WL_CONNECTED) configTime(cfgTzMin * 60L, 0, cfgNtpServer.c_str(), "time.nist.gov");
  // Кнопка «Включить часы» отправляет текущие флажки формы вместе с настройками.
  // Применяем выбранный стиль немедленно, не требуя отдельного сохранения.
  if (server.hasArg("applyclock")) { clockMode = true; releaseRadarBandSprite(); }
  if (clockMode) { drawClockStatic(); updateClock(); }
  server.sendHeader("Location", "/clock");
  server.send(303, "text/plain; charset=utf-8", "");
}

// Включить часы или радар из браузера (без перезагрузки).
void handleMode() {
  bool want = server.arg("m").toInt() == 1;
  if (want != clockMode) toggleClockMode();
  server.sendHeader("Location", server.arg("r") == "clock" ? "/clock" : "/");
  server.send(303, "text/plain; charset=utf-8", "");
}

// Страница «Источники данных» (отдельная вкладка)
String makeWeatherStatusCard();
void handleWeatherPage();
void handleWeatherSave();
void handleInstructionPage();
void handleVolpertPage();

String makeSourcesPage(bool stream = false) {
  auto lblChk = [&](int bit) -> String { return (cfgLabelMask & bit) ? String(" checked") : String(""); };
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
             "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
             "<title>Flight Radar-D &amp; Clock — " + tr("источники данных", "data sources") + "</title>";
  h += R"CSS(<style>
:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}
main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;margin:4px 0 8px}
p{color:#b4d6c8;line-height:1.45}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}
label{display:block;margin:13px 0 6px;color:#bdebd6}input,select{width:100%;padding:12px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white;font-size:16px}
button{width:100%;margin-top:18px;padding:14px;border:0;border-radius:10px;background:#ff9b32;color:#1b1206;font-weight:800;font-size:17px}
.small{font-size:13px;color:#9dbdaf}.langs{display:flex;gap:8px;justify-content:flex-end;margin-top:6px}
.lang{padding:6px 12px;border:1px solid #477b63;border-radius:8px;color:#bdebd6;text-decoration:none;font-size:14px}.lang.on{background:#285541;color:#fff}
.btn{display:block;text-align:center;padding:13px;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700}
.ck{display:flex;align-items:center;gap:10px;margin:13px 0;color:#e5fff5}.ck input{width:auto;margin:0}
.ck input[type=checkbox]{appearance:auto;-webkit-appearance:checkbox;width:18px;height:18px;padding:0;margin:0;accent-color:#65ffb4;flex:0 0 18px}
.diag-card{background:#07160f;border:1px solid #285541;border-radius:11px;padding:12px;margin-top:10px}.diag-head{display:flex;justify-content:space-between;gap:10px;align-items:center;margin-bottom:6px}.diag-on{color:#65ffb4;font-weight:800}.diag-off{color:#9dbdaf;font-weight:800}.diag-grid{display:grid;grid-template-columns:1fr;gap:0}.diag-row{display:flex;justify-content:space-between;gap:12px;border-top:1px solid #244333;padding:7px 0}.diag-key{color:#9dbdaf;flex:0 1 48%}.diag-value{text-align:right;overflow-wrap:anywhere;flex:1;font-weight:650}.diag-error{margin-top:8px;color:#ff9b87;font-size:13px;overflow-wrap:anywhere}
</style></head><body><main>)CSS";
  h += "<div class=\"langs\">" + langLink(0, "🇷🇺 RU") + langLink(1, "🇬🇧 EN") + "</div>";
  h += "<a class=\"btn\" href=\"/\">" + tr("← Назад к радару", "← Back to radar") + "</a>";
  h += "<h1>" + tr("Источники данных", "Data sources") + "</h1>";
  h += "<p class=\"small\">" + tr("Прошивка ", "Firmware ") + String(FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION) + "</p>";
  if (server.hasArg("saved")) h += "<p style=\"color:#65ffb4\">✓ " + tr("Настройки сохранены и применены.", "Settings saved and applied.") + "</p>";
  if (server.arg("err") == "1") h += "<p style=\"color:#ff8a65\">" + tr("Не все поля заполнены. Настройки не сохранены.", "Not all fields are filled in. Nothing was saved.") + "</p>";
  if (server.arg("err") == "2") h += "<p style=\"color:#ff8a65\">" + tr("Интервалы: от 10 до 3600 с (FR24 Live Feed — от 10 с, FR24 API — от 30 с). Настройки не сохранены.", "Intervals: from 10 to 3600 s (Flightradar24: from 30 s). Nothing was saved.") + "</p>";
  h += "<div class=\"status source-line\">" + coloredSourcesHtml() + "</div>";
  h += "<a class=\"btn\" href=\"/api-help\">" + tr("Инструкция: регистрация и API-ключи →", "Guide: registration and API credentials →") + "</a>";
  h += "<a class=\"btn\" href=\"/beta-api\">" + tr("Beta API — дополнительные источники →", "Beta API — additional sources →") + "</a>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Подробная диагностика источников", "Detailed source diagnostics") + "</h2><p class=\"small\">" + tr("Обновляется автоматически каждые 15 секунд. Время указано относительно момента запуска устройства; возраст позиции доступен не у всех API.", "Refreshes automatically every 15 seconds. Times are relative to device uptime; position age is not provided by every API.") + "</p><div id=\"sourceDiagnostics\">" + tr("Загрузка диагностики…", "Loading diagnostics…") + "</div></div>";
  h += R"DIAGJS(<script>
const diagRoot=document.getElementById('sourceDiagnostics');
const isEn=document.documentElement.lang==='en';
const trd=(ru,en)=>isEn?en:ru;
function el(tag,cls,txt){const n=document.createElement(tag);if(cls)n.className=cls;if(txt!==undefined)n.textContent=txt;return n;}
function seconds(v){if(v===null||v===undefined||v<0)return trd('нет данных','not available');if(v<60)return Math.round(v)+' '+trd('с','s');if(v<3600)return Math.floor(v/60)+' '+trd('мин','min')+' '+Math.round(v%60)+' '+trd('с','s');return Math.floor(v/3600)+' '+trd('ч','h')+' '+Math.round((v%3600)/60)+' '+trd('мин','min');}
async function loadDiagnostics(){try{const r=await fetch('/api/sources/diag',{cache:'no-store'});if(!r.ok)throw new Error('HTTP '+r.status);const d=await r.json();diagRoot.replaceChildren();if(!d.sources.length){diagRoot.append(el('p','small',trd('Нет включённых источников.','No sources are enabled.')));return;}for(const s of d.sources){const card=el('div','diag-card');const head=el('div','diag-head');head.append(el('strong','',s.name));head.append(el('span',s.enabled?'diag-on':'diag-off',s.enabled?(s.lastResult===1?trd('ОК','OK'):s.lastResult===0?trd('ОШИБКА','ERROR'):trd('ОЖИДАНИЕ','WAITING')):trd('ВЫКЛЮЧЕН','OFF')));card.append(head);const grid=el('div','diag-grid');const items=[[trd('Последний успешный ответ','Last successful response'),s.lastSuccessAgoSec===null?trd('ещё не было','none yet'):trd('','')+seconds(s.lastSuccessAgoSec)+trd(' назад',' ago')],[trd('Последняя попытка','Last attempt'),s.lastAttemptAgoSec===null?trd('не было','none'):seconds(s.lastAttemptAgoSec)+trd(' назад',' ago')],[trd('Получено / принято','Received / accepted'),s.receivedTotal+' / '+s.accepted],[trd('Возраст самой свежей позиции','Age of freshest position'),s.dataAgeSec===null?trd('нет данных от API','not provided by API'):seconds(s.dataAgeSec)],[trd('HTTP-код','HTTP code'),s.httpCode===0?trd('нет ответа','no response'):String(s.httpCode)]];for(const it of items){const row=el('div','diag-row');row.append(el('span','diag-key',it[0]));row.append(el('span','diag-value',it[1]));grid.append(row);}card.append(grid);if(s.error){card.append(el('div','diag-error',trd('Последняя ошибка: ','Last error: ')+s.error));}diagRoot.append(card);}}catch(e){diagRoot.replaceChildren(el('div','diag-error',trd('Не удалось получить диагностику. Проверьте подключение к устройству.','Could not load diagnostics. Check the device connection.')));}}
loadDiagnostics();setInterval(()=>{if(document.visibilityState==='visible')loadDiagnostics();},15000);
</script>)DIAGJS";
  h += "<form method=\"POST\" action=\"/sourcessave\">";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Фильтрация", "Filtering") + "</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"hidegnd\" value=\"1\"" + String(cfgHideGroundAircraft ? " checked" : "") + "> " +
       tr("Скрывать самолёты на земле", "Hide aircraft on the ground") + "</label>"
       "<label>" + tr("Скрывать самолёты со скоростью не выше, км/ч (0 — только стоящие)", "Hide aircraft at or below this speed, km/h (0 — stationary only)") + "</label>"
       "<input name=\"hidespd\" type=\"number\" min=\"0\" max=\"300\" required value=\"" + String(cfgHideSpeedBelowKmh) + "\">"
       "<label>" + tr("Число подписей с позывными на экране, 1–12", "Number of callsign labels on screen, 1–12") + "</label>"
       "<input name=\"maxlabels\" type=\"number\" min=\"1\" max=\"12\" required value=\"" + String(cfgMaxLabels) + "\"></div>";

  // OpenSky
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>OpenSky</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"osenabled\" value=\"1\"" + String(cfgOpenSkyEnabled ? " checked" : "") + "> " +
       tr("Использовать OpenSky", "Use OpenSky") + "</label>"
       "<label>Client ID</label><input name=\"osid\" autocomplete=\"off\" value=\"" + htmlEscape(cfgOpenSkyClientId) + "\">"
       "<label>Client Secret</label><input name=\"ossec\" type=\"password\" autocomplete=\"new-password\" placeholder=\"" +
       (cfgOpenSkyClientSecret.length() ? tr("Секрет сохранён — введите новый для замены", "Secret saved — enter a new one to replace")
                                        : tr("Вставьте Client Secret", "Paste Client Secret")) + "\">"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"osint\" type=\"number\" step=\"0.1\" min=\"10\" max=\"3600\" required value=\"" +
       String(cfgOpenSkyIntervalMs / 1000.0, 1) + "\">"
       "<p class=\"small\">" + tr("Секрет не показывается в браузере. Пустое поле сохраняет существующий секрет. OpenSky использует OAuth2 Client ID/Secret; соблюдайте текущие лимиты API.",
                                   "The secret is not shown in the browser. An empty field keeps the existing secret. OpenSky uses OAuth2 Client ID/Secret; observe the current API limits.") + "</p>"
       "<p><a class=\"btn\" href=\"/api-help#opensky\">" + tr("Как зарегистрироваться и получить ключи →", "How to register and get credentials →") + "</a>"
       "<a class=\"btn\" href=\"/opensky-import\">" + tr("Загрузить credentials.json →", "Upload credentials.json →") + "</a></p></div>";

  // adsb.fi
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>adsb.fi</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"adsbon\" value=\"1\"" + String(cfgAdsbFiEnabled ? " checked" : "") + "> " +
       tr("Использовать adsb.fi", "Use adsb.fi") + "</label>"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"adsbms\" type=\"number\" step=\"1\" min=\"10\" max=\"3600\" required value=\"" +
       String(cfgAdsbFiIntervalMs / 1000) + "\">"
       "<p class=\"small\">" + tr("Бесплатно, не более 1 запроса в секунду. Для масштабов больше 463 км делается 9 запросов, интервал тогда не меньше 20 с.",
                                   "Free, at most 1 request per second. For scales above 463 km, 9 requests are made and the interval is then at least 20 s.") + "</p></div>";

  // airplanes.live
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>airplanes.live</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"aplon\" value=\"1\"" + String(cfgAirplanesEnabled ? " checked" : "") + "> " +
       tr("Использовать airplanes.live", "Use airplanes.live") + "</label>"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"aplms\" type=\"number\" step=\"1\" min=\"10\" max=\"3600\" required value=\"" +
       String(cfgAirplanesIntervalMs / 1000) + "\">"
       "<p class=\"small\">" + tr("Бесплатный API без ключа, до 250 морских миль, не более 1 запроса в секунду. Только некоммерческое использование, без гарантии работы.",
                                   "Free API, no key, up to 250 nautical miles, at most 1 request per second. Non-commercial use only, no uptime guarantee.") + "</p></div>";

  // adsb.lol
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>adsb.lol</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lolon\" value=\"1\"" + String(cfgAdsbLolEnabled ? " checked" : "") + "> " +
       tr("Использовать adsb.lol", "Use adsb.lol") + "</label>"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"lolms\" type=\"number\" step=\"1\" min=\"10\" max=\"3600\" required value=\"" +
       String(cfgAdsbLolIntervalMs / 1000) + "\">"
       "<p class=\"small\">" + tr("Бесплатный API без ключа, до 250 морских миль, не более 1 запроса в секунду.",
                                   "Free API, no key, up to 250 nautical miles, at most 1 request per second.") + "</p></div>";

  // adsb.one
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>adsb.one</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"oneon\" value=\"1\"" + String(cfgAdsbOneEnabled ? " checked" : "") + "> " +
       tr("Использовать adsb.one", "Use adsb.one") + "</label>"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"onems\" type=\"number\" step=\"1\" min=\"10\" max=\"3600\" required value=\"" +
       String(cfgAdsbOneIntervalMs / 1000) + "\">"
       "<p class=\"small\">" + tr("Бесплатный API без ключа, до 250 морских миль, не более 1 запроса в секунду.",
                                   "Free API, no key, up to 250 nautical miles, at most 1 request per second.") + "</p></div>";

  // Flightradar24
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>Flightradar24</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"fr24on\" value=\"1\"" + String(cfgFr24Enabled ? " checked" : "") + "> " +
       tr("Использовать Flightradar24", "Use Flightradar24") + "</label>"
       "<label>API token</label><input name=\"fr24tok\" type=\"password\" autocomplete=\"new-password\" placeholder=\"" +
       (cfgFr24Token.length() ? tr("Токен сохранён — введите новый для замены", "Token saved — enter a new one to replace")
                             : tr("Вставьте токен API", "Paste API token")) + "\">"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"fr24ms\" type=\"number\" step=\"1\" min=\"30\" max=\"3600\" required value=\"" +
       String(cfgFr24IntervalMs / 1000) + "\">"
       "<p class=\"small\">" + tr("Официальный API Flightradar24: нужен активный API-тариф, запросы расходуют кредиты. Это отдельный платный продукт, не обычная подписка сайта. Минимум 30 с; область запроса — до 300 км от центра.",
                                   "Official Flightradar24 API: an active API plan is required and requests consume credits. This is a separate paid product, not the regular website subscription. Minimum 30 s; query area up to 300 km from center.") + "</p>"
       "<p><a class=\"btn\" href=\"/api-help#flightradar24\">" + tr("Как получить API-токен →", "How to obtain an API token →") + "</a></p></div>";

  // FlyItalyADSB
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Подписи рядом с самолётом", "Labels next to aircraft") + "</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lblcs\" value=\"1\"" + lblChk(1) + "> " + tr("Позывной", "Callsign") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lblalt\" value=\"1\"" + lblChk(2) + "> " + tr("Высота", "Altitude") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lblspd\" value=\"1\"" + lblChk(4) + "> " + tr("Скорость", "Speed") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lbltrk\" value=\"1\"" + lblChk(8) + "> " + tr("Курс", "Heading") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lbldst\" value=\"1\"" + lblChk(16) + "> " + tr("Расстояние от центра", "Distance from center") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lblicao\" value=\"1\"" + lblChk(32) + "> " + tr("ICAO", "ICAO") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"lblroute\" value=\"1\"" + lblChk(64) + "> " + tr("Маршрут: вылет > прилёт (если известен)", "Route: departure > arrival (if known)") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"showtype\" value=\"1\"" + String(cfgShowAircraftType ? " checked" : "") + "> " + tr("Показывать тип самолёта", "Show aircraft type") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"showfl\" value=\"1\"" + String(cfgShowFlightNumber ? " checked" : "") + "> " + tr("Показывать номер рейса, если передан", "Show flight number when provided") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"showreg\" value=\"1\"" + String(cfgShowRegistration ? " checked" : "") + "> " + tr("Показывать регистрацию, если передана", "Show registration when provided") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"showgndlbl\" value=\"1\"" + String(cfgShowGroundLabel ? " checked" : "") + "> " + tr("Показывать статус «земля / воздух», если передан", "Show ground / airborne status when provided") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"showagelbl\" value=\"1\"" + String(cfgShowAgeLabel ? " checked" : "") + "> " + tr("Показывать возраст позиции, если передан", "Show position age when provided") + "</label>"
       "<label>" + tr("Единицы подписей", "Label units") + "</label><select name=\"lblunit\">"
       "<option value=\"0\"" + String(cfgLabelUnits == 0 ? " selected" : "") + ">" + tr("метрические (км, км/ч)", "metric (km, km/h)") + "</option>"
       "<option value=\"1\"" + String(cfgLabelUnits == 1 ? " selected" : "") + ">" + tr("авиационные (FL, kt, nm)", "aviation (FL, kt, nm)") + "</option></select>"
       "<label>" + tr("Размер шрифта подписей", "Label font size") + "</label><select name=\"lblfont\">"
       "<option value=\"1\"" + String(cfgLabelFont == 1 ? " selected" : "") + ">" + tr("Мелкий", "Small") + "</option>"
       "<option value=\"2\"" + String(cfgLabelFont == 2 ? " selected" : "") + ">" + tr("Средний", "Medium") + "</option>"
       "<option value=\"4\"" + String(cfgLabelFont == 4 ? " selected" : "") + ">" + tr("Крупный", "Large") + "</option></select>"
       "<p class=\"small\">" + tr("Подписи выводятся строками в порядке списка. Размер шрифта и интервалы между строками подстраиваются автоматически.",
                                   "Labels are displayed in separate lines. Font size and line spacing adjust automatically.") + "</p></div>";

  // Вариант и размер значков воздушных судов.
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Значок самолёта", "Aircraft marker") + "</h2>"
       "<label>" + tr("Вид значка", "Marker shape") + "</label><select name=\"acicon\">"
       "<option value=\"0\"" + String(cfgAircraftIcon == 0 ? " selected" : "") + ">" + tr("Жёлтый силуэт самолёта", "Yellow aircraft silhouette") + "</option>"
       "<option value=\"1\"" + String(cfgAircraftIcon == 1 ? " selected" : "") + ">" + tr("Красный треугольник", "Red triangle") + "</option></select>"
       "<label>" + tr("Размер значка", "Marker size") + "</label><select name=\"acsize\">"
       "<option value=\"1\"" + String(cfgAircraftIconSize == 1 ? " selected" : "") + ">" + tr("Маленький", "Small") + "</option>"
       "<option value=\"2\"" + String(cfgAircraftIconSize == 2 ? " selected" : "") + ">" + tr("Средний", "Medium") + "</option>"
       "<option value=\"3\"" + String(cfgAircraftIconSize == 3 ? " selected" : "") + ">" + tr("Крупный", "Large") + "</option></select>"
       "<p class=\"small\">" + tr("Размер и форма применяются сразу после сохранения и сохраняются после перезапуска. Треугольник поворачивается по курсу самолёта; перед ним есть фиолетовая линия длиной 15 пикселей.",
                                   "Shape and size apply immediately after saving and persist after reboot. The triangle rotates with the aircraft heading and has a 15-pixel purple line ahead of it.") + "</p></div>";

  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Погода", "Weather") + "</h2><p class=\"small\">" +
       tr("Выбор источника погоды для часов 12–14, ключи API и ссылки на регистрацию и документацию.",
          "Choose the weather source for clock styles 12–14, API keys, and links to registration and docs.") + "</p>"
       "<a class=\"btn\" href=\"/weather\">" + tr("Настройка источников погоды →", "Weather source settings →") + "</a></div>";
  h += makeWeatherStatusCard();
  // Карта под радаром (границы, побережья, реки и озёра).
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Карта под радаром", "Radar map") + "</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"mapon\" value=\"1\"" + String(cfgMapEnabled ? " checked" : "") + "> " +
       tr("Показывать карту под сеткой", "Show map under the grid") + "</label>"
       "<p class=\"small\">" + tr("Тёмно-синяя карта мира: границы стран, побережья, крупные реки и озёра. Дороги не показываются. Изменение применяется на следующем кадре радара после сохранения.",
                                   "Dark-blue world map: country borders, coastlines, major rivers and large lakes. Roads are not shown. The change applies on the next radar frame after saving.") + "</p>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"apton\" value=\"1\"" + String(cfgAirportsEnabled ? " checked" : "") + "> " +
       tr("Показывать крупные аэропорты", "Show large airports") + "</label>"
       "<p class=\"small\">" + tr("Точка и трёхбуквенный код (IATA) каждого крупного аэропорта мира. Коды видны при масштабе 200 км и ближе; текущий аэропорт центра выделен жёлтым.",
                                   "A dot and the three-letter IATA code of every large airport in the world. Codes are shown at 200 km scale and closer; the current centre airport is highlighted in yellow.") + "</p></div>";

  // История перемещения самолётов (следы позади значков).
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Следы самолётов", "Aircraft trails") + "</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"trailson\" value=\"1\"" + String(cfgTrailsEnabled ? " checked" : "") + "> " +
       tr("Показывать историю движения", "Show movement history") + "</label>"
       "<label>" + tr("Длительность следа", "Trail duration") + "</label><select name=\"trailsec\">"
       "<option value=\"30\"" + String(cfgTrailDurationSec == 30 ? " selected" : "") + ">30 " + tr("секунд", "seconds") + "</option>"
       "<option value=\"60\"" + String(cfgTrailDurationSec == 60 ? " selected" : "") + ">60 " + tr("секунд", "seconds") + "</option>"
       "<option value=\"120\"" + String(cfgTrailDurationSec == 120 ? " selected" : "") + ">120 " + tr("секунд", "seconds") + "</option></select>"
       "<p class=\"small\">" + tr("След отображает предыдущие положения самолёта. Функцию можно отключить (по умолчанию выключена); длительность хранится после перезагрузки.",
                                   "Trails show previous aircraft positions in one colour. They are off by default; you can enable them. Duration is saved across reboots.") + "</p></div>";

  flushPart(h, stream);
  h += "<div class=\"card\"><h2>FlyItalyADSB</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"flyon\" value=\"1\"" + String(cfgFlyItalyEnabled ? " checked" : "") + "> " +
       tr("Использовать FlyItalyADSB", "Use FlyItalyADSB") + "</label>"
       "<label>API key</label><input name=\"flykey\" type=\"password\" autocomplete=\"new-password\" placeholder=\"" +
       (cfgFlyItalyKey.length() ? tr("Ключ сохранён — введите новый для замены", "Key saved — enter a new one to replace")
                                : tr("Вставьте ключ API", "Paste API key")) + "\">"
       "<p class=\"small\">" + tr("Бесплатный ключ выдаётся по e-mail на flyitalyadsb.com. Опрос раз в 30 секунд, радиус до 500 км. Источник учитывается в диагностике.",
                                   "The free key is issued by e-mail at flyitalyadsb.com. Polling every 30 seconds, radius up to 500 km. The source is listed in diagnostics.") + "</p>"
       "<p><a class=\"btn\" href=\"https://flyitalyadsb.com/data/api/\" target=\"_blank\" rel=\"noopener\">" + tr("Получить ключ →", "Get a key →") + "</a></p></div>";
  h += "<button type=\"submit\">" + tr("Сохранить", "Save") + "</button></form>";
  h += "</main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

String makeApiHelpPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
    "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>Flight Radar-D &amp; Clock — " + tr("регистрация и API-ключи", "registration and API credentials") + "</title>";
  h += R"CSS(<style>:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}main{max-width:680px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:19px;margin:4px 0 10px}p,li{color:#b4d6c8;line-height:1.5}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}.small{font-size:13px;color:#9dbdaf}.btn{display:block;text-align:center;padding:13px;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700}.tag{color:#65ffb4;font-weight:800}.paid{color:#ffd18b;font-weight:800}code{overflow-wrap:anywhere;color:#fff;background:#06150f;padding:2px 4px;border-radius:4px}a{color:#83dfff}pre{white-space:pre-wrap;overflow-wrap:anywhere;background:#06150f;padding:12px;border-radius:9px;color:#e5fff5}</style></head><body><main>)CSS";
  h += "<a class=\"btn\" href=\"/sources\">" + tr("← Назад к источникам данных", "← Back to data sources") + "</a>";
  h += "<h1>" + tr("Регистрация и API-ключи", "Registration and API credentials") + "</h1>";
  h += "<p>" + tr("На этой странице собраны официальные инструкции для источников, которым требуются учётные данные. Не отправляйте ключи на сторонние сайты и не публикуйте их.", "This page contains official instructions for sources that require credentials. Do not send keys to third-party sites or publish them.") + "</p>";
  flushPart(h, stream);
  h += "<div class=\"card\" id=\"opensky\"><h2>OpenSky Network</h2><p class=\"tag\">" + tr("Аккаунт и API-клиент можно создать бесплатно; применяются лимиты API.", "Account and API client can be created for free; API limits apply.") + "</p><ol>";
  h += "<li>" + tr("Откройте официальный сайт OpenSky и зарегистрируйте аккаунт либо войдите в существующий.", "Open the official OpenSky website and register an account or sign in.") + "</li>";
  h += "<li>" + tr("Перейдите в Account и найдите раздел API Clients. Создайте новый API-клиент.", "Go to Account and find API Clients. Create a new API client.") + "</li>";
  h += "<li>" + tr("Скачайте предложенный файл credentials.json. Официальный формат содержит поля clientId и clientSecret.", "Download the provided credentials.json file. The official format contains clientId and clientSecret fields.") + "</li>";
  h += "<li>" + tr("Вернитесь в Flight Radar-D & Clock → Источники данных → OpenSky → «Загрузить credentials.json», выберите скачанный файл и подтвердите загрузку.", "Return to Flight Radar-D & Clock → Data sources → OpenSky → Upload credentials.json, select the downloaded file and submit it.") + "</li>";
  h += "<li>" + tr("После импорта проверьте Client ID и включите флажок «Использовать OpenSky». Если нужно, нажмите «Сохранить» на странице источников.", "After import, check the Client ID and enable Use OpenSky. If needed, press Save on the data sources page.") + "</li></ol>";
  h += "<p class=\"small\">" + tr("Формат файла (пример, используйте свои значения):", "Credential file format (example; use your own values):") + "</p><pre>{\"clientId\": \"your-client-id-api-client\",\n \"clientSecret\": \"your-client-secret\"}</pre>";
  h += "<p class=\"small\">" + tr("Импорт принимает официальный формат camelCase, а также client_id/client_secret. Ключи сохраняются только в NVS на устройстве; файл не включается в резервную копию общей конфигурации. Не загружайте его на общедоступные компьютеры.", "Import accepts the official camelCase format and client_id/client_secret aliases. Credentials are saved only in the device's NVS and are not included in the general configuration backup. Do not upload the file on public computers.") + "</p>";
  h += "<a class=\"btn\" href=\"https://opensky-network.org/\" target=\"_blank\" rel=\"noopener\">" + tr("Открыть OpenSky Network →", "Open OpenSky Network →") + "</a>";
  h += "<a class=\"btn\" href=\"https://opensky-network.org/my-opensky/account\" target=\"_blank\" rel=\"noopener\">" + tr("Открыть Account / API Clients →", "Open Account / API Clients →") + "</a>";
  h += "<a class=\"btn\" href=\"https://openskynetwork.github.io/opensky-api/rest.html#authentication\" target=\"_blank\" rel=\"noopener\">" + tr("Официальная документация API и авторизации →", "Official API and authentication documentation →") + "</a>";
  h += "<a class=\"btn\" href=\"/opensky-import\">" + tr("Перейти к загрузке credentials.json →", "Go to credentials.json upload →") + "</a></div>";
  flushPart(h, stream);
  h += "<div class=\"card\" id=\"flightradar24\"><h2>Flightradar24 API</h2><p class=\"paid\">" + tr("Внимание: требуется отдельная платная подписка именно на API и API-кредиты.", "Note: a separate paid API subscription and API credits are required.") + "</p><ol>";
  h += "<li>" + tr("Откройте портал Flightradar24 API и создайте аккаунт или войдите.", "Open the Flightradar24 API portal and create an account or sign in.") + "</li>";
  h += "<li>" + tr("В разделе Subscription & credits выберите и активируйте API-план. Обычная подписка сайта Flightradar24 не даёт доступ к API.", "In Subscription & credits, choose and activate an API plan. The regular Flightradar24 website subscription does not provide API access.") + "</li>";
  h += "<li>" + tr("Откройте Key management → Create token, задайте имя токена и сохраните его в безопасном месте. Портал может не показывать токен повторно.", "Open Key management → Create token, name the token, and store it securely. The portal may not show the token again.") + "</li>";
  h += "<li>" + tr("В настройках источников вставьте токен в поле API token и нажмите «Сохранить». Запросы расходуют кредиты, учитывайте выбранный интервал опроса.", "Paste the token into the API token field on Data Sources and press Save. Requests consume credits, so consider the polling interval.") + "</li></ol>";
  h += "<a class=\"btn\" href=\"https://fr24api.flightradar24.com/docs/getting-started\" target=\"_blank\" rel=\"noopener\">" + tr("Официальное руководство по началу работы →", "Official getting-started guide →") + "</a>";
  h += "<a class=\"btn\" href=\"https://fr24api.flightradar24.com/docs/authentication\" target=\"_blank\" rel=\"noopener\">" + tr("Официальная инструкция по токену →", "Official token instructions →") + "</a></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Источники без ключей", "Sources that do not need API keys") + "</h2><p>adsb.fi, airplanes.live, adsb.lol и adsb.one в текущей прошивке работают без ввода API-ключа. Для них регистрация на странице источников не требуется. Соблюдайте условия использования и ограничения запросов каждого сервиса.</p></div>";
  h += "<a class=\"btn\" href=\"/sources\">" + tr("Вернуться к настройкам источников", "Return to data source settings") + "</a></main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

void handleApiHelpPage() {
  sendPageStreamed([]() { makeApiHelpPage(true); });
}

String makeOpenSkyImportPage() {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
    "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>OpenSky credentials JSON</title>";
  h += R"CSS(<style>:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}main{max-width:620px;margin:auto;padding:18px}h1{font-size:24px;color:#65ffb4}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}p{color:#b4d6c8;line-height:1.5}.small{font-size:13px;color:#9dbdaf}.btn,button{display:block;width:100%;text-align:center;padding:13px;border:0;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700;font-size:16px;cursor:pointer}input[type=file]{display:block;width:100%;margin:14px 0;padding:10px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white}button{background:#ff9b32;color:#1b1206}a{color:#83dfff}</style></head><body><main>)CSS";
  h += "<a class=\"btn\" href=\"/sources\">" + tr("← Назад к источникам данных", "← Back to data sources") + "</a><h1>" + tr("Загрузка учётных данных OpenSky", "Upload OpenSky credentials") + "</h1>";
  if (server.hasArg("saved")) h += "<p style=\"color:#65ffb4\">✓ " + tr("Client ID и Client Secret сохранены на устройстве. Проверьте включение OpenSky на странице источников.", "Client ID and Client Secret have been saved to the device. Check whether OpenSky is enabled on the Data Sources page.") + "</p>";
  h += "<div class=\"card\"><p>" + tr("Выберите оригинальный credentials.json, скачанный из личного кабинета OpenSky. Файл должен содержать clientId и clientSecret. Секрет не отображается после загрузки и не входит в резервную копию конфигурации.", "Select the original credentials.json downloaded from your OpenSky account. The file must contain clientId and clientSecret. The secret is not displayed after upload and is not included in configuration backups.") + "</p><form method=\"post\" action=\"/opensky/import\" enctype=\"multipart/form-data\" onsubmit=\"return confirm('" + tr("Сохранить Client ID и Client Secret из выбранного файла в устройство?", "Save Client ID and Client Secret from this file to the device?") + "')\"><input type=\"file\" name=\"credentials\" accept=\".json,application/json\" required><button type=\"submit\">" + tr("Загрузить и сохранить OpenSky", "Upload and save OpenSky credentials") + "</button></form><p class=\"small\">" + tr("Допустимые поля: clientId/clientSecret (официальный формат) или client_id/client_secret. Максимальный размер файла — 8 КБ.", "Accepted fields: clientId/clientSecret (official format) or client_id/client_secret. Maximum file size is 8 KB.") + "</p><a class=\"btn\" href=\"/api-help#opensky\">" + tr("Как получить этот файл →", "How to get this file →") + "</a></div></main></body></html>";
  return h;
}

void handleOpenSkyImportPage() {
  server.send(200, "text/html; charset=utf-8", makeOpenSkyImportPage());
}


String makeBetaApiPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
             "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
             "<title>Flight Radar-D &amp; Clock — Beta API</title>";
  h += R"CSS(<style>
:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}
main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;margin:4px 0 8px}
p{color:#b4d6c8;line-height:1.45}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}
label{display:block;margin:13px 0 6px;color:#bdebd6}input{width:100%;padding:12px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white;font-size:16px}
button{width:100%;margin-top:18px;padding:14px;border:0;border-radius:10px;background:#ff9b32;color:#1b1206;font-weight:800;font-size:17px}
.small{font-size:13px;color:#9dbdaf}.btn{display:block;text-align:center;padding:13px;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700}
.ck{display:flex;align-items:center;gap:10px;margin:13px 0;color:#e5fff5}.ck input{width:auto;margin:0}
.diag-card{background:#07160f;border:1px solid #285541;border-radius:11px;padding:12px;margin-top:10px}.diag-head{display:flex;justify-content:space-between;gap:10px;align-items:center;margin-bottom:6px}.diag-row{display:flex;justify-content:space-between;gap:12px;border-top:1px solid #244333;padding:7px 0}.diag-error{margin-top:8px;color:#ff9b87;font-size:13px;overflow-wrap:anywhere}
</style></head><body><main>)CSS";
  h += "<a class=\"btn\" href=\"/sources\">" + tr("← К основным источникам", "← Back to main sources") + "</a>";
  h += "<h1>Beta API</h1><p class=\"small\">" + tr("Дополнительные экспериментальные источники. Основные источники не изменяются.", "Additional experimental sources. Primary sources remain unchanged.") + "</p>";
  if (server.hasArg("saved")) h += "<p style=\"color:#65ffb4\">✓ " + tr("Настройки сохранены и применены.", "Settings saved and applied.") + "</p>";
  if (server.arg("err") == "1") h += "<p style=\"color:#ff8a65\">" + tr("Проверьте адрес, порт и интервалы.", "Check the host, port and intervals.") + "</p>";
  h += "<form method=\"POST\" action=\"/beta-api-save\">";
  flushPart(h, stream);
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>FR24 Live Feed</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"fr24webon\" value=\"1\"" + String(cfgFr24WebEnabled ? " checked" : "") + "> " +
       tr("Использовать FR24 Live Feed", "Use FR24 Live Feed") + "</label>"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"fr24webms\" type=\"number\" min=\"10\" max=\"3600\" required value=\"" + String(cfgFr24WebIntervalMs / 1000) + "\">"
       "<p class=\"small\">" + tr("Неофициальный Live Feed сайта FR24, не официальный платный API. При включении работает отдельно и приостанавливает остальные источники самолётов. Интервал — от 10 с.", "Unofficial FR24 website Live Feed, not the paid official API. When enabled, it runs standalone and pauses the other aircraft sources. Minimum interval is 10 s.") + "</p></div>";

  flushPart(h, stream);


  // Подписи рядом с самолётом
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>FR24 Standard API</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"f24son\" value=\"1\"" + String(cfgFr24sEnabled ? " checked" : "") + "> " +
       tr("Использовать FR24 Standard API", "Use FR24 Standard API") + "</label>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"f24s1on\" value=\"1\"" + String(cfgFr24sPrimaryEnabled ? " checked" : "") + "> " + tr("Использовать основной адрес", "Use primary address") + "</label>"
       "<label>" + tr("Основной сервер — IP / имя", "Primary server — IP / host") + "</label><input name=\"f24shost\" maxlength=\"63\" value=\"" + htmlEscape(cfgFr24sHost) + "\">"
       "<label>" + tr("Порт основного сервера", "Primary server port") + "</label><input name=\"f24sport\" type=\"number\" min=\"1\" max=\"65535\" value=\"" + String(cfgFr24sPort) + "\">"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"f24s2on\" value=\"1\"" + String(cfgFr24sEnabled2 ? " checked" : "") + "> " + tr("Использовать альтернативный адрес 1", "Use alternative address 1") + "</label>"
       "<label>" + tr("Альтернативный сервер 1 — IP / имя", "Alternative server 1 — IP / host") + "</label><input name=\"f24sh2\" maxlength=\"63\" value=\"" + htmlEscape(cfgFr24sHost2) + "\">"
       "<label>" + tr("Порт альтернативного сервера 1", "Alternative server 1 port") + "</label><input name=\"f24sp2\" type=\"number\" min=\"1\" max=\"65535\" value=\"" + String(cfgFr24sPort2) + "\">"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"f24s3on\" value=\"1\"" + String(cfgFr24sEnabled3 ? " checked" : "") + "> " + tr("Использовать альтернативный адрес 2", "Use alternative address 2") + "</label>"
       "<label>" + tr("Альтернативный сервер 2 — IP / имя", "Alternative server 2 — IP / host") + "</label><input name=\"f24sh3\" maxlength=\"63\" value=\"" + htmlEscape(cfgFr24sHost3) + "\">"
       "<label>" + tr("Порт альтернативного сервера 2", "Alternative server 2 port") + "</label><input name=\"f24sp3\" type=\"number\" min=\"1\" max=\"65535\" value=\"" + String(cfgFr24sPort3) + "\">"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"f24sms\" type=\"number\" min=\"" + String(FR24_STANDARD_MIN_INTERVAL_MS / 1000) + "\" max=\"" + String(FR24_STANDARD_MAX_INTERVAL_MS / 1000) + "\" required value=\"" + String(cfgFr24sIntervalMs / 1000) + "\">"
       "<p class=\"small\">" + tr("Локальный сервер FR24 Standard API в вашей сети, без токена. Самолёты без ICAO хранятся по внутреннему ID FR24.", "Local FR24 Standard API server on your network, no token. Aircraft without ICAO are stored by the internal FR24 ID.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>fr24-rest-Test</h2>"
       "<label class=\"ck\"><input type=\"checkbox\" name=\"fr24rton\" value=\"1\"" + String(cfgFr24RestTestEnabled ? " checked" : "") + "> " +
       tr("Использовать fr24-rest-Test", "Use fr24-rest-Test") + "</label>"
       "<label>" + tr("Интервал опроса, с", "Polling interval, s") + "</label><input name=\"fr24rtms\" type=\"number\" min=\"15\" max=\"3600\" required value=\"" + String(cfgFr24RestTestIntervalMs / 1000) + "\">"
       "</div>";
  h += "<button type=\"submit\">" + tr("Сохранить настройки Beta API", "Save Beta API settings") + "</button></form>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Диагностика Beta API", "Beta API diagnostics") + "</h2><div id=\"betaDiag\">" + tr("Загрузка…", "Loading…") + "</div></div>";
  h += R"JS(<script>
const root=document.getElementById('betaDiag'),en=document.documentElement.lang==='en';
const t=(ru,eng)=>en?eng:ru;
function el(tag,txt){const n=document.createElement(tag);n.textContent=txt;return n;}
async function refresh(){try{const r=await fetch('/api/sources/diag',{cache:'no-store'});if(!r.ok)throw Error('HTTP '+r.status);const d=await r.json();root.replaceChildren();const rows=d.sources.filter(x=>x.name==='FR24 Standard API'||x.name==='fr24-rest-Test'||x.name==='FR24 Live Feed');if(!rows.length){root.append(el('p',t('Нет данных диагностики.','No diagnostics yet.')));return;}for(const x of rows){const c=el('div','');c.className='diag-card';const head=el('div','');head.className='diag-head';head.append(el('strong',x.name),el('span',x.enabled?(x.lastResult===1?'OK':x.lastResult===0?'ERROR':t('ОЖИДАНИЕ','WAITING')):t('ВЫКЛЮЧЕН','OFF')));c.append(head);for(const p of [[t('Получено / принято','Received / accepted'),x.receivedTotal+' / '+x.accepted],[t('HTTP-код','HTTP code'),x.httpCode||t('нет ответа','no response')],[t('Последняя ошибка','Last error'),x.error||'—']]){const row=el('div','');row.className='diag-row';row.append(el('span',p[0]),el('strong',String(p[1])));c.append(row);}root.append(c);}}catch(e){root.replaceChildren(el('p',t('Не удалось получить диагностику.','Could not load diagnostics.')));}}
refresh();setInterval(()=>{if(document.visibilityState==='visible')refresh();},15000);
</script>)JS";
  h += "</main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

void handleBetaApiPage() { sendPageStreamed([]() { makeBetaApiPage(true); }); }

void handleSourcesPage() { sendPageStreamed([]() { makeSourcesPage(true); }); }

void handleSourcesSave() {
  if (!server.hasArg("osid") || !server.hasArg("osint") || !server.hasArg("adsbms") || !server.hasArg("aplms") ||
      !server.hasArg("lolms") || !server.hasArg("onems") || !server.hasArg("fr24ms")) {
    server.sendHeader("Location", "/sources?err=1");
    server.send(303, "text/plain; charset=utf-8", "");
    return;
  }
  double osS = server.arg("osint").toDouble();
  double adS = server.arg("adsbms").toDouble();
  double apS = server.arg("aplms").toDouble();
  double loS = server.arg("lolms").toDouble();
  double onS = server.arg("onems").toDouble();
  double frS = server.arg("fr24ms").toDouble();
  if (osS < 10 || osS > 3600 || adS < 10 || adS > 3600 || apS < 10 || apS > 3600 ||
      loS < 10 || loS > 3600 || onS < 10 || onS > 3600 || frS < 30 || frS > 3600) {
    server.sendHeader("Location", "/sources?err=2");
    server.send(303, "text/plain; charset=utf-8", "");
    return;
  }
  String osid = server.arg("osid"); osid.trim();
  String newSecret = server.arg("ossec");

  preferences.begin("deskradar", false);
  preferences.putInt("osenabled", server.hasArg("osenabled") ? 1 : 0);
  const int hideSpd = server.hasArg("hidespd") ? constrain(server.arg("hidespd").toInt(), 0, 300) : cfgHideSpeedBelowKmh;
  preferences.putInt("hidespd", hideSpd);
  const int maxLbl = server.hasArg("maxlabels") ? constrain(server.arg("maxlabels").toInt(), 1, MAX_LABELS) : cfgMaxLabels;
  preferences.putInt("maxlbl", maxLbl);
  cfgMaxLabels = maxLbl;
  preferences.putBool("hidegnd", server.hasArg("hidegnd") && server.arg("hidegnd") == "1");
  preferences.putString("osid", osid);
  if (newSecret.length() > 0) preferences.putString("ossec", newSecret);
  preferences.putInt("osintms", (int)lround(osS * 1000.0));
  preferences.putInt("adsbon", server.hasArg("adsbon") ? 1 : 0);
  preferences.putInt("adsbms", (int)lround(adS * 1000.0));
  preferences.putInt("aplon", server.hasArg("aplon") ? 1 : 0);
  preferences.putInt("aplms", (int)lround(apS * 1000.0));
  preferences.putInt("lolon", server.hasArg("lolon") ? 1 : 0);
  preferences.putInt("lolms", (int)lround(loS * 1000.0));
  preferences.putInt("oneon", server.hasArg("oneon") ? 1 : 0);
  preferences.putInt("onems", (int)lround(onS * 1000.0));
  preferences.putInt("fr24on", server.hasArg("fr24on") ? 1 : 0);
  preferences.putInt("fr24ms", (int)lround(frS * 1000.0));
  String newFrTok = server.arg("fr24tok"); newFrTok.trim();
  if (newFrTok.length() > 0) preferences.putString("fr24tok", newFrTok);
  preferences.putInt("flyon", server.hasArg("flyon") ? 1 : 0);
  String newFlyKey = server.arg("flykey"); newFlyKey.trim();
  if (newFlyKey.length() > 0) preferences.putString("flykey", newFlyKey);
  int lblMask = 0;
  if (server.hasArg("lblcs"))   lblMask |= 1;
  if (server.hasArg("lblalt"))  lblMask |= 2;
  if (server.hasArg("lblspd"))  lblMask |= 4;
  if (server.hasArg("lbltrk"))  lblMask |= 8;
  if (server.hasArg("lbldst"))  lblMask |= 16;
  if (server.hasArg("lblicao")) lblMask |= 32;
  if (server.hasArg("lblroute")) lblMask |= 64;
  int lblUnit = server.arg("lblunit").toInt() == 1 ? 1 : 0;
  int lblFont = server.hasArg("lblfont") ? server.arg("lblfont").toInt() : cfgLabelFont;
  if (lblFont != 1 && lblFont != 2 && lblFont != 4) lblFont = 1;
  preferences.putInt("lblmask", lblMask);
  preferences.putBool("showtype", server.hasArg("showtype"));
  preferences.putBool("showfl", server.hasArg("showfl"));
   preferences.putBool("showreg", server.hasArg("showreg"));
   preferences.putBool("showgndlbl", server.hasArg("showgndlbl"));
   preferences.putBool("showagelbl", server.hasArg("showagelbl"));
  preferences.putInt("lblunit", lblUnit);
  preferences.putInt("lblfont", lblFont);
  int aircraftIcon = server.hasArg("acicon") ? server.arg("acicon").toInt() : cfgAircraftIcon;
  if (aircraftIcon != 0 && aircraftIcon != 1) aircraftIcon = 0;
  int aircraftIconSize = server.hasArg("acsize") ? server.arg("acsize").toInt() : cfgAircraftIconSize;
  if (aircraftIconSize < 1 || aircraftIconSize > 3) aircraftIconSize = 2;
  preferences.putInt("acicon", aircraftIcon);
  preferences.putInt("acsize", aircraftIconSize);
  bool mapEnabled = server.hasArg("mapon");
  preferences.putInt("mapon", mapEnabled ? 1 : 0);
  bool airportsEnabled = server.hasArg("apton");
  preferences.putInt("apton", airportsEnabled ? 1 : 0);
  bool trailsEnabled = server.hasArg("trailson");
  int trailSeconds = server.hasArg("trailsec") ? server.arg("trailsec").toInt() : cfgTrailDurationSec;
  if (trailSeconds != 30 && trailSeconds != 60 && trailSeconds != 120) trailSeconds = 120;
  preferences.putInt("trailon", trailsEnabled ? 1 : 0);
  preferences.putInt("trailsec", trailSeconds);
  preferences.end();

  // Применяем сразу, без перезагрузки устройства.
  bool credsChanged = (osid != cfgOpenSkyClientId) || newSecret.length() > 0;
  cfgHideGroundAircraft = server.hasArg("hidegnd") && server.arg("hidegnd") == "1";
  cfgHideSpeedBelowKmh = hideSpd;
  cfgOpenSkyEnabled = server.hasArg("osenabled");
  cfgOpenSkyClientId = osid;
  if (newSecret.length() > 0) cfgOpenSkyClientSecret = newSecret;
  cfgOpenSkyIntervalMs = (unsigned long)lround(osS * 1000.0);
  cfgAdsbFiEnabled = server.hasArg("adsbon");
  cfgAdsbFiIntervalMs = (unsigned long)lround(adS * 1000.0);
  cfgAirplanesEnabled = server.hasArg("aplon");
  cfgAirplanesIntervalMs = (unsigned long)lround(apS * 1000.0);
  cfgAdsbLolEnabled = server.hasArg("lolon");
  cfgAdsbLolIntervalMs = (unsigned long)lround(loS * 1000.0);
  cfgAdsbOneEnabled = server.hasArg("oneon");
  cfgAdsbOneIntervalMs = (unsigned long)lround(onS * 1000.0);
  cfgFr24Enabled = server.hasArg("fr24on");
  cfgFr24IntervalMs = (unsigned long)lround(frS * 1000.0);
  if (newFrTok.length() > 0) cfgFr24Token = newFrTok;
  cfgFlyItalyEnabled = server.hasArg("flyon");
  if (newFlyKey.length() > 0) cfgFlyItalyKey = newFlyKey;
  cfgLabelMask = lblMask;
  cfgShowAircraftType = server.hasArg("showtype");
  cfgShowFlightNumber = server.hasArg("showfl");
   cfgShowRegistration = server.hasArg("showreg");
   cfgShowGroundLabel = server.hasArg("showgndlbl");
   cfgShowAgeLabel = server.hasArg("showagelbl");
  cfgLabelUnits = lblUnit;
  cfgLabelFont = lblFont;
  cfgAircraftIcon = aircraftIcon;
  cfgAircraftIconSize = aircraftIconSize;
  cfgTrailsEnabled = trailsEnabled;
  cfgMapEnabled = mapEnabled;
  cfgAirportsEnabled = airportsEnabled;
  cfgTrailDurationSec = trailSeconds;
  if (!cfgTrailsEnabled) clearAircraftTrails();
  applySourcesChanged(credsChanged);
  // Применяем параметры подписей и значка сразу, без перезагрузки устройства.
  if (!clockMode) drawRadarScreen(true);

  // Возврат на страницу источников (с запасным вариантом через meta refresh).
  server.sendHeader("Location", "/sources?saved=1");
  server.send(303, "text/html; charset=utf-8",
              "<!doctype html><meta charset=\"utf-8\"><meta http-equiv=\"refresh\" content=\"0;url=/sources?saved=1\">"
              "<a href=\"/sources?saved=1\">OK</a>");
}

void handleBetaApiSave() {
  String host = server.arg("f24shost"); host.trim();
  const int port = server.arg("f24sport").toInt();
  String host2 = server.arg("f24sh2"); host2.trim();
  const int port2 = server.arg("f24sp2").toInt();
  String host3 = server.arg("f24sh3"); host3.trim();
  const int port3 = server.arg("f24sp3").toInt();
  const bool primaryOn = server.hasArg("f24s1on");
  const bool alt2On = server.hasArg("f24s2on");
  const bool alt3On = server.hasArg("f24s3on");
  const double standardSec = server.arg("f24sms").toDouble();
  const double restSec = server.arg("fr24rtms").toDouble();
  const double frWebS = server.arg("fr24webms").toDouble();
  auto validHostPort = [](const String& h, int p) {
    return h.length() <= 63 && h.indexOf(' ') < 0 && h.indexOf('/') < 0 &&
           (h.length() == 0 || (p >= 1 && p <= 65535));
  };
  if (!validHostPort(host, port) || !validHostPort(host2, port2) || !validHostPort(host3, port3) ||
      (primaryOn && host.length() == 0) || (alt2On && host2.length() == 0) || (alt3On && host3.length() == 0) ||
      standardSec < FR24_STANDARD_MIN_INTERVAL_MS / 1000.0 || standardSec > FR24_STANDARD_MAX_INTERVAL_MS / 1000.0 ||
      restSec < 15 || restSec > 3600 || frWebS < 10 || frWebS > 3600) {
    server.sendHeader("Location", "/beta-api?err=1");
    server.send(303, "text/plain; charset=utf-8", "");
    return;
  }
  preferences.begin("deskradar", false);
  preferences.putInt("f24son", server.hasArg("f24son") ? 1 : 0);
  preferences.putString("f24shost", host);
  preferences.putInt("f24sport", port);
  preferences.putBool("f24s1on", primaryOn);
  preferences.putString("f24sh2", host2);
  preferences.putInt("f24sp2", port2);
  preferences.putBool("f24s2on", alt2On);
  preferences.putString("f24sh3", host3);
  preferences.putInt("f24sp3", port3);
  preferences.putBool("f24s3on", alt3On);
  preferences.putInt("f24sms", (int)lround(standardSec * 1000.0));
  preferences.putBool("fr24rt_on", server.hasArg("fr24rton"));
  preferences.putInt("fr24rt_ms", (int)lround(restSec * 1000.0));
  preferences.putBool("fr24webon", server.hasArg("fr24webon"));
  preferences.putInt("fr24webms", (int)lround(frWebS * 1000.0));
  preferences.end();

  cfgFr24sEnabled = server.hasArg("f24son");
  cfgFr24sHost = host;
  cfgFr24sPort = port;
  cfgFr24sPrimaryEnabled = primaryOn;
  cfgFr24sHost2 = host2;
  cfgFr24sPort2 = port2;
  cfgFr24sEnabled2 = alt2On;
  cfgFr24sHost3 = host3;
  cfgFr24sPort3 = port3;
  cfgFr24sEnabled3 = alt3On;
  cfgFr24sIntervalMs = (unsigned long)lround(standardSec * 1000.0);
  cfgFr24RestTestEnabled = server.hasArg("fr24rton");
  cfgFr24RestTestIntervalMs = (unsigned long)lround(restSec * 1000.0);
  const bool fr24WebWasEnabled = cfgFr24WebEnabled;
  cfgFr24WebEnabled = server.hasArg("fr24webon");
  cfgFr24WebIntervalMs = (unsigned long)lround(frWebS * 1000.0);
  srcFr24Web.nextAt = 0;
  if (fr24WebWasEnabled != cfgFr24WebEnabled) { aircraftCount = 0; haveSuccessfulData = false; lastFetchOkAt = 0; clearAircraftTrails(); }
  // Настройки применены; FR24 Standard API продолжит опрос по расписанию.
  srcFr24RestTest.nextAt = 0;
  if (!clockMode) drawRadarScreen(true);
  server.sendHeader("Location", "/beta-api?saved=1");
  server.send(303, "text/plain; charset=utf-8", "");
}

// Страница «Масштабы радара»: листание кнопкой, список масштабов, показ по кругу.
String makeScalesPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
             "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
             "<title>Flight Radar-D &amp; Clock — " + tr("масштабы радара", "radar scales") + "</title>";
  h += R"CSS(<style>
:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}
main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;margin:4px 0 8px}
p{color:#b4d6c8;line-height:1.45}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}
input{padding:12px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white;font-size:16px}
button{width:100%;margin-top:18px;padding:14px;border:0;border-radius:10px;background:#ff9b32;color:#1b1206;font-weight:800;font-size:17px}
.small{font-size:13px;color:#9dbdaf}.langs{display:flex;gap:8px;justify-content:flex-end;margin-top:6px}
.lang{padding:6px 12px;border:1px solid #477b63;border-radius:8px;color:#bdebd6;text-decoration:none;font-size:14px}.lang.on{background:#285541;color:#fff}
.btn{display:block;text-align:center;padding:13px;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700}
.opt{display:flex;flex-wrap:wrap;align-items:center;gap:10px;margin:10px 0;padding:12px;border:1px solid #477b63;border-radius:10px;cursor:pointer;color:#e5fff5}
.opt input[type=checkbox]{width:auto;margin:0}.ck{display:flex;align-items:center;gap:10px;margin:13px 0}.ck input{width:auto}
</style></head><body><main>)CSS";
  h += "<div class=\"langs\">" + langLink(0, "🇷🇺 RU") + langLink(1, "🇬🇧 EN") + "</div>";
  h += "<a class=\"btn\" href=\"/\">" + tr("← Назад к радару", "← Back to radar") + "</a>";
  h += "<h1>" + tr("Масштабы радара", "Radar scales") + "</h1>";
  h += "<p class=\"small\">" + tr("Прошивка ", "Firmware ") + String(FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION) + "</p>";
  if (server.hasArg("saved")) h += "<p style=\"color:#65ffb4\">✓ " + tr("Настройки сохранены и применены.", "Settings saved and applied.") + "</p>";
  if (server.arg("err") == "1") h += "<p style=\"color:#ff8a65\">" + tr("Отметьте хотя бы один масштаб. Настройки не сохранены.", "Select at least one scale. Nothing was saved.") + "</p>";
  flushPart(h, stream);
  h += "<form method=\"POST\" action=\"/scalessave\"><div class=\"card\"><h2>" + tr("Листание кнопкой", "Button paging") + "</h2>";
  h += "<label class=\"ck\"><input type=\"checkbox\" name=\"scpaging\" value=\"1\"" + String(cfgScalePaging ? " checked" : "") + "> " +
       tr("Листать масштабы коротким нажатием кнопки", "Page through scales with a short button press") + "</label>";
  h += "<p class=\"small\">" + tr("Дополнительная функция. Если выключить, короткое нажатие в режиме радара ничего не меняет, удержание 3 секунды по-прежнему переключает часы и радар.",
                                    "Optional. If off, a short press in radar mode does nothing; holding for 3 seconds still switches between clock and radar.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Масштабы в списке", "Scales in the list") + "</h2>";
  h += "<p class=\"small\">" + tr("Галочки задают, какие масштабы листаются кнопкой и идут по кругу. Справа — сколько секунд показывается масштаб при показе по кругу (от 3 до 3600).",
                                    "Checkboxes choose which scales are paged by the button and shown in the loop. On the right: seconds each scale is shown in the loop (3 to 3600).") + "</p>";
  for (int i = 0; i < RADII_COUNT; i++) {
    h += "<label class=\"opt\"><input type=\"checkbox\" name=\"sc" + String(i) + "\" value=\"1\"" +
         String((cfgScaleMask & (1U << i)) ? " checked" : "") + "> " + rangeText(RADII_KM[i]) +
         "<span class=\"small\" style=\"margin-left:auto\">" + tr("показ, с", "show, s") + "</span>"
         "<input type=\"number\" name=\"scdur" + String(i) + "\" min=\"3\" max=\"3600\" value=\"" + String(cfgScaleDur[i]) +
         "\" style=\"width:78px\"></label>";
  }
  h += "<label class=\"ck\"><input type=\"checkbox\" name=\"scauto\" value=\"1\"" + String(cfgScaleAuto ? " checked" : "") + "> " +
       tr("Показывать отмеченные масштабы по кругу", "Show the checked scales in a loop") + "</label>";
  h += "<p class=\"small\">" + tr("При включённом показе по кругу кнопкой появляется пункт «АВТО»: при выборе показывается картинка радара со значками масштабов, а через пару секунд запускается показ по кругу.",
                                    "With the loop on, the button gets an AUTO item: while it is selected a radar picture with scale icons is shown, and the loop starts after a moment.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Автопоиск самолётов", "Aircraft auto-search") + "</h2>";
  h += "<label class=\"ck\"><input type=\"checkbox\" name=\"srchon\" value=\"1\"" + String(cfgSearchEnabled ? " checked" : "") + "> " +
       tr("Искать самолёты, если на экране их нет", "Search for aircraft when none are on screen") + "</label>";
  h += "<label style=\"display:block;margin:13px 0 6px;color:#bdebd6\">" + tr("Ждать на каждом масштабе, мин", "Wait at each scale, min") + "</label>"
       "<input name=\"srchmin\" type=\"number\" min=\"1\" max=\"120\" value=\"" + String(cfgSearchMin) + "\" style=\"width:100px\">";
  h += "<p class=\"small\">" + tr("Если на экране нет ни одного самолёта указанное время, радар переключается на следующий масштаб и ждёт там столько же, и так до 400 км, пока не появится хотя бы один самолёт. На этом масштабе он остаётся. Если самолёты снова пропадут на то же время, поиск продолжится вверх. Не работает, пока включён показ масштабов по кругу.",
                                    "If no aircraft are on screen for the set time, the radar switches to the next scale and waits there the same time, up to 400 km, until at least one aircraft appears. It then stays at that scale. If the aircraft disappear again for the same time, the search continues upward. Not active while the scale loop is on.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Автомасштаб по числу самолётов", "Auto-scale by aircraft count") + "</h2>";
  h += "<label class=\"ck\"><input type=\"checkbox\" name=\"cntscon\" value=\"1\"" + String(cfgCountScaleOn ? " checked" : "") + "> " +
       tr("Менять масштаб по числу самолётов", "Change the scale by aircraft count") + "</label>";
  h += "<label style=\"display:block;margin:13px 0 6px;color:#bdebd6\">" + tr("Максимум самолётов на экране", "Maximum aircraft on screen") + "</label>"
       "<input name=\"cntmax\" type=\"number\" min=\"1\" max=\"200\" value=\"" + String(cfgCountMax) + "\" style=\"width:100px\">";
  h += "<p class=\"small\">" + tr("Самолётов больше максимума — масштаб уменьшается. Если самолётов нет минуту — масштаб увеличивается, до 400 км. Пока эта функция включена, она заменяет автопоиск выше.",
                                    "More aircraft than the maximum — the scale decreases. No aircraft for one minute — the scale increases, up to 400 km. While this is on, it replaces the auto-search above.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Случайный аэропорт", "Random airport") + "</h2>";
  h += "<label class=\"ck\"><input type=\"checkbox\" name=\"rndapt\" value=\"1\"" + String(cfgRandomAptOn ? " checked" : "") + "> " +
       tr("Менять аэропорт случайно", "Switch to a random airport") + "</label>";
  h += "<label style=\"display:block;margin:13px 0 6px;color:#bdebd6\">" + tr("Через сколько минут менять, мин", "Change every, min") + "</label>"
       "<input name=\"rndmin\" type=\"number\" min=\"1\" max=\"1440\" value=\"" + String(cfgRandomAptMin) + "\" style=\"width:100px\">";
  h += "<p class=\"small\">" + tr("Центр радара и погода переходят на случайный аэропорт из списка, масштаб становится 50 км. Это временно: после перезагрузки снова включается аэропорт, выбранный на главной странице.",
                                    "The radar centre and weather switch to a random airport from the list, and the scale becomes 50 km. This is temporary: after a restart, the airport chosen on the main page is used again.") + "</p></div>";
  h += "<button type=\"submit\">" + tr("Сохранить", "Save") + "</button></form>";
  h += "</main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

void handleScalesPage() { sendPageStreamed([]() { makeScalesPage(true); }); }

void handleScalesSave() {
  uint16_t mask = 0;
  for (int i = 0; i < RADII_COUNT; i++) {
    if (server.hasArg("sc" + String(i))) mask |= (uint16_t)(1U << i);
  }
  if (mask == 0) {
    server.sendHeader("Location", "/scales?err=1");
    server.send(303, "text/plain; charset=utf-8", "");
    return;
  }
  bool paging = server.hasArg("scpaging");
  bool autoOn = server.hasArg("scauto");
  bool srchOn = server.hasArg("srchon");
  int srchMin = cfgSearchMin;
  if (server.hasArg("srchmin")) {
    int v = server.arg("srchmin").toInt();
    if (v >= 1 && v <= 120) srchMin = v;
  }
  bool cntOn = server.hasArg("cntscon");
  int cntMax = cfgCountMax;
  if (server.hasArg("cntmax")) {
    int v = server.arg("cntmax").toInt();
    if (v >= 1 && v <= 200) cntMax = v;
  }
  bool rndOn = server.hasArg("rndapt");
  int rndMin = cfgRandomAptMin;
  if (server.hasArg("rndmin")) {
    int v = server.arg("rndmin").toInt();
    if (v >= 1 && v <= 1440) rndMin = v;
  }
  int durs[RADII_COUNT];
  for (int i = 0; i < RADII_COUNT; i++) {
    durs[i] = cfgScaleDur[i];
    if (server.hasArg("scdur" + String(i))) {
      int v = server.arg("scdur" + String(i)).toInt();
      if (v >= 3 && v <= 3600) durs[i] = v;
    }
  }
  preferences.begin("deskradar", false);
  preferences.putInt("scpaging", paging ? 1 : 0);
  preferences.putInt("scmask", mask);
  preferences.putInt("scauto", autoOn ? 1 : 0);
  preferences.putInt("srchon", srchOn ? 1 : 0);
  preferences.putInt("srchmin", srchMin);
  preferences.putInt("cntscon", cntOn ? 1 : 0);
  preferences.putInt("cntmax", cntMax);
  preferences.putInt("rndapt", rndOn ? 1 : 0);
  preferences.putInt("rndmin", rndMin);
  preferences.putInt("scautoact", autoOn ? 1 : 0);
  for (int i = 0; i < RADII_COUNT; i++) {
    String k = "scdur" + String(i);
    preferences.putInt(k.c_str(), durs[i]);
  }
  preferences.end();
  cfgScalePaging = paging;
  cfgScaleMask = mask;
  cfgScaleAuto = autoOn;
  scaleAutoActive = autoOn;
  cfgSearchEnabled = srchOn;
  cfgSearchMin = srchMin;
  cfgCountScaleOn = cntOn;
  cfgCountMax = cntMax;
  cfgRandomAptOn = rndOn;
  cfgRandomAptMin = rndMin;
  countScaleEmptySince = millis();
  randomAptNextAt = 0;               // таймер пересчитается со следующего цикла
  searchEmptySince = millis();
  for (int i = 0; i < RADII_COUNT; i++) cfgScaleDur[i] = durs[i];
  scaleSince = millis();
  if (scaleSelectPending) {
    scaleSelectPending = false;
    if (!clockMode) drawRadarScreen(true);
  }
  server.sendHeader("Location", "/scales?saved=1");
  server.send(303, "text/html; charset=utf-8",
              "<!doctype html><meta charset=\"utf-8\"><meta http-equiv=\"refresh\" content=\"0;url=/scales?saved=1\">"
              "<a href=\"/scales?saved=1\">OK</a>");
}

void drawSetupMessage(const String& line1, const String& line2, const String& line3) {
  staticDirty = true;
  tft.fillScreen(C_BG);
  tft.setTextDatum(textdatum_t::middle_center);
  // Unicode font: use a font with extended glyphs for Cyrillic instead of
  // the default built-in ASCII-only bitmap fonts.
  tft.setFont(&fonts::lgfxJapanGothicP_12);
  tft.setTextColor(C_CYAN, C_BG);
  tft.drawString("FLIGHT RADAR-D & CLOCK", CX, 45);
  tft.setTextColor(C_WHITE, C_BG);
  tft.drawString(line1, CX, 88);
  tft.drawString(line2, CX, 113);
  tft.setTextColor(C_YELLOW, C_BG);
  tft.drawString(line3, CX, 151);
  tft.setTextColor(C_GREEN, C_BG);
  tft.drawString(apMode ? "http://192.168.4.1" : WiFi.localIP().toString(), CX, 185);
  tft.setTextColor(C_GRAY, C_BG);
  tft.drawString("v" FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION, CX, 215);
  tft.setFont(nullptr);
}

String makeNetworkPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") + "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>" + tr("Сеть и IP", "Network and IP") + "</title>";
  h += R"NET(<style>:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}main{max-width:620px;margin:auto;padding:18px}h1{color:#65ffb4;font-size:25px}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}label{display:block;margin:13px 0 6px;color:#bdebd6}input,select{width:100%;padding:12px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white;font-size:16px}button,.btn{display:block;width:100%;margin-top:14px;padding:13px;border:0;border-radius:10px;background:#ff9b32;color:#1b1206;font-weight:800;font-size:16px;text-align:center;text-decoration:none}.small{font-size:13px;color:#9dbdaf;line-height:1.45}.row{display:grid;grid-template-columns:1fr 1fr;gap:10px}</style></head><body><main>)NET";
  h += "<h1>" + tr("Сеть и IP-адрес", "Network and IP address") + "</h1><p class=\"small\">" + tr("Эти параметры относятся к подключению к домашнему Wi-Fi. Если не уверены, оставьте DHCP — адрес выдаст роутер.", "These settings apply to the home Wi-Fi connection. If unsure, keep DHCP and let your router assign the address.") + "</p>";
  {
    // Текущее подключение к домашней сети (только чтение)
    auto row = [](const String& label, const String& value) {
      return String("<p style=\"margin:6px 0\"><span class=\"small\">") + label + "</span><br><b>" + htmlEscape(value) + "</b></p>";
    };
    flushPart(h, stream);
    h += "<div class=\"card\"><h2 style=\"font-size:18px;color:#65ffb4;margin:0 0 8px\">" + tr("Текущее подключение", "Current connection") + "</h2>";
    if (!apMode && WiFi.status() == WL_CONNECTED) {
      h += row(tr("Сеть (SSID)", "Network (SSID)"), WiFi.SSID());
      h += row(tr("IP-адрес", "IP address"), WiFi.localIP().toString());
      h += row(tr("Шлюз", "Gateway"), WiFi.gatewayIP().toString());
      h += row(tr("Маска подсети", "Subnet mask"), WiFi.subnetMask().toString());
      h += row("DNS 1", WiFi.dnsIP(0).toString());
      h += row("STA MAC", hardwareStaMacString());
      h += row(tr("Уровень сигнала", "Signal strength"), String(WiFi.RSSI()) + " dBm");
      h += row(tr("Адрес по имени (mDNS)", "Name address (mDNS)"), "http://" + mdnsHostName() + ".local");
      h += row(tr("Серийный номер", "Serial number"), deviceSerial());
    } else {
      h += "<p class=\"small\">" + tr("Домашняя сеть не подключена. Работает точка доступа RADAR.", "Home network is not connected. The RADAR access point is active.") + "</p>";
    }
    h += "</div>";
  }
  // Поля формы: в DHCP показываем текущие значения подключения, при статическом IP — сохранённые
  bool netUp = !apMode && WiFi.status() == WL_CONNECTED;
  String fIp = (cfgStaticIpEnabled || !netUp) ? cfgStaticIp : WiFi.localIP().toString();
  String fGw = (cfgStaticIpEnabled || !netUp) ? cfgGateway : WiFi.gatewayIP().toString();
  String fMask = (cfgStaticIpEnabled || !netUp) ? cfgSubnet : WiFi.subnetMask().toString();
  String fDns1 = (cfgStaticIpEnabled || !netUp) ? cfgDns1 : WiFi.dnsIP(0).toString();
  // В DHCP второй DNS в форме всегда 77.88.8.8 (Yandex DNS); при статическом IP — сохранённое значение
  String fDns2 = cfgStaticIpEnabled ? cfgDns2 : String("77.88.8.8");
  flushPart(h, stream);
  h += "<form method=\"POST\" action=\"/netsave\"><div class=\"card\"><label>" + tr("Режим IP", "IP mode") + "</label><select name=\"ipmode\"><option value=\"dhcp\"" + String(!cfgStaticIpEnabled ? " selected" : "") + ">DHCP — " + tr("автоматически", "automatic") + "</option><option value=\"static\"" + String(cfgStaticIpEnabled ? " selected" : "") + ">" + tr("Статический IP вручную", "Manual static IP") + "</option></select>";
  h += "<label>" + tr("IP-адрес устройства", "Device IP address") + "</label><input name=\"ip\" value=\"" + htmlEscape(fIp) + "\" inputmode=\"decimal\" placeholder=\"192.168.0.80\">";
  h += "<label>" + tr("Шлюз / IP роутера", "Gateway / router IP") + "</label><input name=\"gw\" value=\"" + htmlEscape(fGw) + "\" inputmode=\"decimal\" placeholder=\"192.168.0.1\">";
  h += "<label>" + tr("Маска подсети", "Subnet mask") + "</label><input name=\"mask\" value=\"" + htmlEscape(fMask) + "\" inputmode=\"decimal\" placeholder=\"255.255.255.0\">";
  h += "<div class=\"row\"><div><label>DNS 1</label><input name=\"dns1\" value=\"" + htmlEscape(fDns1) + "\" inputmode=\"decimal\" placeholder=\"192.168.0.1\"></div><div><label>DNS 2</label><input name=\"dns2\" value=\"" + htmlEscape(fDns2) + "\" inputmode=\"decimal\" placeholder=\"8.8.8.8\"></div></div>";
  h += "<label>" + tr("Имя прибора в сети: radar-…", "Device network name: radar-…") + "</label><input name=\"mdnssfx\" maxlength=\"8\" value=\"" + htmlEscape(loadMdnsSuffix()) + "\" placeholder=\"kitchen\">";
  h += "<p class=\"small\">" + tr("Адрес прибора: http://radar.local, а если задан суффикс — http://radar-суффикс.local. Суффикс от 1 до 8 символов: латиница, цифры, дефис. Пусто — radar.local.", "Device address: http://radar.local, or http://radar-suffix.local when a suffix is set. Suffix 1 to 8 characters: Latin letters, digits, hyphen. Empty — radar.local.") + "</p>";
  h += "<p class=\"small\">" + tr("Перед сохранением убедитесь, что статический IP находится в подсети роутера и не занят другим устройством. После сохранения устройство перезапустится. При неверном адресе можно подключиться к точке доступа RADAR и вернуть DHCP.", "Make sure the static IP is in your router's subnet and is not used by another device. The device restarts after saving. If the address is wrong, connect to the RADAR access point and restore DHCP.") + "</p><button type=\"submit\">" + tr("Сохранить сеть и перезапустить", "Save network and restart") + "</button></div></form><a class=\"btn\" style=\"background:#285541;color:white\" href=\"/system\">" + tr("← Назад к конфигурации устройства", "← Back to device configuration") + "</a></main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

void handleNetworkPage() { sendPageStreamed([]() { makeNetworkPage(true); }); }

bool parseIpField(const String& value, IPAddress& out, bool optional = false) {
  String v = value; v.trim();
  if (optional && v.length() == 0) { out = IPAddress(0,0,0,0); return true; }
  return out.fromString(v);
}

void handleNetworkSave() {
  String mode = server.arg("ipmode");
  bool useStatic = (mode == "static");
  IPAddress ip, gw, mask, dns1, dns2;
  String ipS = server.arg("ip"), gwS = server.arg("gw"), maskS = server.arg("mask"), dns1S = server.arg("dns1"), dns2S = server.arg("dns2");
  if (useStatic && (!parseIpField(ipS, ip) || !parseIpField(gwS, gw) || !parseIpField(maskS, mask) || !parseIpField(dns1S, dns1, true) || !parseIpField(dns2S, dns2, true))) {
    server.send(400, "text/html; charset=utf-8", "<!doctype html><meta charset=utf-8><p>" + tr("Ошибка: проверьте IP, шлюз, маску и DNS. Формат: 192.168.0.80", "Error: check IP, gateway, subnet mask and DNS. Format: 192.168.0.80") + "</p><a href=/network>" + tr("Назад", "Back") + "</a>");
    return;
  }
  preferences.begin("deskradar", false);
  preferences.putString("mdnssfx", sanitizeMdnsSuffix(server.arg("mdnssfx")));
  preferences.putBool("st_ip_on", useStatic);
  if (useStatic) {
    preferences.putString("st_ip", ipS); preferences.putString("st_gw", gwS); preferences.putString("st_mask", maskS);
    preferences.putString("st_dns1", dns1S); preferences.putString("st_dns2", dns2S);
  }
  preferences.end();
  server.send(200, "text/html; charset=utf-8", "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><body style='font:18px system-ui;background:#07120f;color:#e5fff5;padding:24px'><h2>" + tr("Настройки сети сохранены", "Network settings saved") + "</h2><p>" + tr("Устройство перезапускается. При статическом IP откройте новый адрес устройства.", "Device is restarting. With a static IP, open the device's new address.") + "</p></body>");
  delay(700);
  ESP.restart();
}

// Ограничение ширины текста для круглого экрана: учитываем радиус круга и высоту строки.
int bootTextMaxWidth(int y, int fontSize) {
  const float safeRadius = 116.0f; // небольшой отступ от края стекла
  int verticalReach = abs(y - CY) + fontSize / 2 + 2;
  if (verticalReach >= (int)safeRadius) return 0;
  float halfWidth = sqrtf(safeRadius * safeRadius - (float)verticalReach * verticalReach);
  return max(0, (int)(halfWidth * 2.0f) - 4);
}

void drawBootFitText(const String& text, int y, uint16_t color, int preferredSize) {
  tft.setTextDatum(textdatum_t::middle_center);
  const int sizes[] = {24, 16, 12};
  for (int i = 0; i < 3; i++) {
    int size = sizes[i];
    if (size > preferredSize) continue;
    if (size == 24) tft.setFont(&fonts::lgfxJapanGothic_24);
    else if (size == 16) tft.setFont(&fonts::lgfxJapanGothic_16);
    else tft.setFont(&fonts::lgfxJapanGothicP_12);
    if ((int)tft.textWidth(text.c_str()) <= bootTextMaxWidth(y, size)) {
      tft.setTextColor(color, C_BG);
      tft.drawString(text, CX, y);
      tft.setFont(nullptr);
      return;
    }
  }
  // Последняя страховка: самый компактный Unicode-шрифт.
  tft.setFont(&fonts::lgfxJapanGothicP_12);
  tft.setTextColor(color, C_BG);
  tft.drawString(text, CX, y);
  tft.setFont(nullptr);
}

void drawBootNetworkInfo() {
  staticDirty = true;
  tft.fillScreen(C_BG);
  bool homeNetwork = !apMode && WiFi.status() == WL_CONNECTED;
  String ip = homeNetwork ? WiFi.localIP().toString() : WiFi.softAPIP().toString();

  // Все надписи выводятся заглавными. Размер текста подбирается по безопасной
  // ширине круглой области дисплея 240x240, чтобы длинные строки не обрезались.
  drawBootFitText("FLIGHT RADAR-D & CLOCK", 25, C_CYAN, 12);

  if (homeNetwork) {
    // Сначала заголовок, ниже — фактическое имя подключённой сети Wi-Fi.
    String networkName = WiFi.SSID();
    if (networkName.length() == 0) networkName = cfgWifiSsid;
    drawBootFitText(cfgLang == 1 ? "YOUR NETWORK" : "ВАША СЕТЬ", 46, C_GREEN, 16);
    drawBootFitText(networkName, 69, C_WHITE, 16);
    drawBootFitText(ip, 108, C_YELLOW, 24);
    drawBootFitText(cfgLang == 1 ? "SETTINGS" : "НАСТРОЙКИ", 146, C_WHITE, 16);
    drawBootFitText(String("HTTP://") + ip, 172, C_GREEN, 12);
    // mDNS-адрес, если сервис запущен (см. mdnsHostName / MDNS.begin при подключении к домашней сети)
    String mdnsUpper = mdnsHostName();
    mdnsUpper.toUpperCase();
    drawBootFitText(String("HTTP://") + mdnsUpper + ".LOCAL", 190, C_GRAY, 12);
  } else {
    // В режиме точки доступа выделяем имя сети по центру. Не дублируем IP
    // отдельной крупной строкой: вместо него — заголовок НАСТРОЙКИ/SETTINGS,
    // а URL показываем крупнее и сразу под заголовком.
    drawBootFitText(cfgLang == 1 ? "YOUR NETWORK" : "ВАША СЕТЬ", 39, C_GREEN, 16);
    drawBootFitText("RADAR", 61, C_YELLOW, 24);
    // Password is shown on the physical startup screen while the RADAR AP is active.
    drawBootFitText(cfgLang == 1 ? (String("PASSWORD: ") + effectiveRadarApPassword()) : (String("ПАРОЛЬ: ") + effectiveRadarApPassword()), 84, C_WHITE, 12);
    if (cfgLang == 1) {
      drawBootFitText("HOME WI-FI NOT", 104, C_WHITE, 12);
      drawBootFitText("CONNECTED", 116, C_WHITE, 12);
      drawBootFitText("BUTTON: CLOCK", 128, C_GRAY, 12);
    } else {
      drawBootFitText("ДОМАШНИЙ WI-FI", 104, C_WHITE, 12);
      drawBootFitText("НЕ ПОДКЛЮЧЕН", 116, C_WHITE, 12);
      drawBootFitText("КНОПКА: ЧАСЫ", 128, C_GRAY, 12);
    }
    drawBootFitText(cfgLang == 1 ? "SETTINGS" : "НАСТРОЙКИ", 154, C_WHITE, 22);
    drawBootFitText(String("HTTP://") + ip, 180, C_GREEN, 15);
  }

  drawBootFitText(String("V") + FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION, 212, C_GRAY, 12);
}

void handleRoot() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  makePage(true);
  server.sendContent("");
}

void handleLang() {
  int v = (server.arg("l") == "en") ? 1 : 0;
  cfgLang = v;
  preferences.begin("deskradar", false);
  preferences.putInt("lang", v);
  preferences.end();
  server.sendHeader("Location", "/");
  server.send(303, "text/plain; charset=utf-8", "");
}

void handleSave() {
  if (!server.hasArg("ssid") ||
      !server.hasArg("city") || !server.hasArg("lat") ||
      !server.hasArg("lon") || !server.hasArg("radius")) {
    server.send(400, "text/plain; charset=utf-8", tr("Не все обязательные поля заполнены.", "Not all required fields are filled in."));
    return;
  }
  String ssid = server.arg("ssid"); ssid.trim();
  String city = server.arg("city"); city.trim();
  double lat = server.arg("lat").toDouble();
  double lon = server.arg("lon").toDouble();
  int ri = server.arg("radius").toInt();
  if (lat < -90 || lat > 90 || lon < -180 || lon > 180 || ri < 0 || ri >= RADII_COUNT || city.length() == 0) {
    server.send(400, "text/plain; charset=utf-8", tr("Проверьте координаты, город и масштаб.", "Check the coordinates, city and scale."));
    return;
  }
  String apt = server.arg("apt"); apt.trim();
  if (apt.length() > 8) apt = apt.substring(0, 8);
  int units = server.hasArg("units") ? server.arg("units").toInt() : cfgUnits;
  if (units != 0 && units != 1) units = 0;
  int customKm = cfgCustomRangeKm;
  if (server.hasArg("custom")) {
    String cv = server.arg("custom");
    cv.trim();
    if (cv.length() == 0) {
      customKm = 0;
    } else {
      double v = cv.toDouble();
      double km = (units == 1) ? v * 1.609344 : v;
      if (v <= 0 || km < 1 || km > RADAR_MAX_RANGE_KM) {
        server.send(400, "text/plain; charset=utf-8", tr("Свой масштаб: от 1 до 926 км (500 NM).", "Custom scale: from 1 to 926 km (500 NM)."));
        return;
      }
      customKm = (int)lround(km);
    }
  }
  // Сохраняем домашний аэропорт (с главной страницы). Активный случайный аэропорт здесь не меняется.
  homeCity = city;
  homeAirportCode = apt;
  homeCenterLat = lat;
  homeCenterLon = lon;
  String newPass = server.arg("wpass");
  preferences.begin("deskradar", false);
  preferences.putString("ssid", ssid);
  if (newPass.length() > 0) preferences.putString("wpass", newPass);
  preferences.putString("city", city);
  preferences.putString("apt", apt);
  preferences.putInt("units", units);
  preferences.putInt("customkm", customKm);
  preferences.putDouble("lat", lat);
  preferences.putDouble("lon", lon);
  preferences.putInt("radius", ri);
  preferences.end();
  server.send(200, "text/html; charset=utf-8",
              String("<!doctype html><html lang=\"") + (cfgLang == 1 ? "en" : "ru") +
              "\"><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>" +
              tr("Настройки сохранены", "Settings saved") +
              "</title><body style=\"font:18px system-ui;background:#07120f;color:#e5fff5;padding:24px\"><h2>" +
              tr("Настройки сохранены", "Settings saved") + "</h2><p>" +
              tr("Устройство перезапускается. Страница настроек откроется автоматически после перезапуска.",
                 "The device is restarting. The settings page reopens automatically after the restart.") +
              "</p><p id=\"s\">" + tr("Ожидание устройства…", "Waiting for the device…") +
              "</p><script>let n=0;async function back(){n++;document.getElementById('s').textContent='" +
              tr("Проверка соединения… (", "Checking connection… (") +
              "'+n+')';try{let r=await fetch('/?t='+Date.now(),{cache:'no-store'});if(r.ok){location.replace('/');return;}}catch(e){}setTimeout(back,1500)}setTimeout(back,2500);</script></body></html>");
  delay(1200);
  ESP.restart();
}

// ---------- Резервная копия и восстановление настроек ----------
// Обычная копия не содержит секреты. Полная копия шифруется AES-256-GCM.
struct BackupKeySpec { const char* key; char type; };
static const BackupKeySpec CONFIG_BACKUP_KEYS[] = {
  {"ssid",'s'}, {"mdnssfx",'s'}, {"st_ip_on",'b'}, {"st_ip",'s'}, {"st_gw",'s'}, {"st_mask",'s'}, {"st_dns1",'s'}, {"st_dns2",'s'},
  {"city",'s'}, {"apt",'s'}, {"lat",'d'}, {"lon",'d'}, {"radius",'i'}, {"osintms",'i'},
  {"units",'i'}, {"lang",'i'}, {"customkm",'i'}, {"tzmin",'i'}, {"autosync",'i'}, {"ntpserver",'s'}, {"mode",'i'},
  {"noclk",'i'}, {"norad",'i'}, {"brnst",'i'}, {"brdst",'i'}, {"nightoff",'i'},
  {"clockstyle",'i'}, {"hormove",'i'}, {"gyromove",'i'}, {"ilsmove",'i'}, {"terrmove",'i'}, {"wxprov",'i'}, {"wxtemp",'i'}, {"wxpress",'i'}, {"clockmask",'i'}, {"clockauto",'i'}, {"clockautoact",'i'},
  {"osenabled",'i'}, {"adsbon",'i'}, {"adsbms",'i'}, {"aplon",'i'}, {"aplms",'i'}, {"lolon",'i'}, {"lolms",'i'},
  {"oneon",'i'}, {"onems",'i'}, {"fr24on",'i'}, {"fr24ms",'i'}, {"fr24webon",'b'}, {"fr24webms",'i'}, {"fr24cfgv",'i'}, {"f24son",'i'}, {"fr24rt_on",'b'}, {"fr24rt_ms",'i'}, {"f24shost",'s'}, {"f24sport",'i'}, {"f24s1on",'b'}, {"f24sh2",'s'}, {"f24sp2",'i'}, {"f24s2on",'b'}, {"f24sh3",'s'}, {"f24sp3",'i'}, {"f24s3on",'b'}, {"f24sms",'i'}, {"flyon",'i'}, {"lblmask",'i'}, {"lblunit",'i'},
  {"lblfont",'i'}, {"lblver",'i'}, {"showtype",'b'}, {"showfl",'b'}, {"showreg",'b'}, {"showgndlbl",'b'}, {"showagelbl",'b'}, {"hidegnd",'b'}, {"hidespd",'i'}, {"maxlbl",'i'}, {"acicon",'i'}, {"acsize",'i'}, {"selicao",'s'}, {"trksel",'i'}, {"trailon",'i'}, {"trailsec",'i'}, {"mapon",'i'}, {"apton",'i'}, {"scpaging",'i'}, {"scmask",'i'},
  {"scauto",'i'}, {"scver",'i'}, {"srchon",'i'}, {"srchmin",'i'}, {"scautoact",'i'},
  {"cntscon",'i'}, {"cntmax",'i'}, {"rndapt",'i'}, {"rndmin",'i'}, {"rndpaused",'i'},
  {"cdur0",'i'}, {"cdur1",'i'}, {"cdur2",'i'}, {"cdur3",'i'}, {"cdur4",'i'}, {"cdur5",'i'}, {"cdur6",'i'},
  {"cdur7",'i'}, {"cdur8",'i'}, {"cdur9",'i'}, {"cdur10",'i'}, {"cdur11",'i'}, {"cdur12",'i'}, {"cdur13",'i'},
  {"scdur0",'i'}, {"scdur1",'i'}, {"scdur2",'i'}, {"scdur3",'i'}, {"scdur4",'i'}, {"scdur5",'i'}, {"scdur6",'i'}, {"scdur7",'i'}
};
static const size_t CONFIG_BACKUP_KEY_COUNT = sizeof(CONFIG_BACKUP_KEYS) / sizeof(CONFIG_BACKUP_KEYS[0]);

bool isSecretConfigKey(const char* key) {
  if (!key) return false;
  return strcmp(key, "wpass") == 0 ||       // Wi-Fi password
         strcmp(key, "osid") == 0 ||         // OpenSky Client ID (credential)
         strcmp(key, "ossec") == 0 ||        // OpenSky Client Secret
         strcmp(key, "fr24tok") == 0 ||      // Flightradar24 API token
         strcmp(key, "flykey") == 0 ||       // FlyItalyADSB API key
        strcmp(key, "stadiakey") == 0 ||     // Stadia Maps API key
         strcmp(key, "wxowm") == 0 ||         // OpenWeatherMap API key
         strcmp(key, "wxws") == 0;            // WeatherStack API key
}
static constexpr size_t CONFIG_UPLOAD_MAX = 16384;
static char* configUploadBuffer = nullptr;   // выделяется только на время загрузки конфига
static bool ensureConfigUploadBuffer() {
  if (!configUploadBuffer) configUploadBuffer = (char*)malloc(CONFIG_UPLOAD_MAX + 1);
  return configUploadBuffer != nullptr;
}
static size_t configUploadSize = 0;
static bool configUploadTooLarge = false;
static bool configUploadStarted = false;
static bool configUploadFinished = false;
static const char* CONFIG_BACKUP_HEADER_KEYS[] = {"X-Backup-Password"};

void addBackupEntry(JsonArray entries, const char* key, char type) {
  JsonArray row = entries.add<JsonArray>();
  row.add(key); row.add(String(type));
  if (type == 's') row.add(preferences.getString(key, ""));
  else if (type == 'b') row.add(preferences.getBool(key, false));
  else if (type == 'd') row.add(preferences.getDouble(key, 0.0));
  else row.add(preferences.getInt(key, 0));
}

void addBackupStringValue(JsonArray entries, const char* key, const String& value) {
  JsonArray row = entries.add<JsonArray>();
  row.add(key); row.add("s"); row.add(value);
}

void addBackupIntValue(JsonArray entries, const char* key, int value) {
  JsonArray row = entries.add<JsonArray>();
  row.add(key); row.add("i"); row.add(value);
}

void addBackupBoolValue(JsonArray entries, const char* key, bool value) {
  JsonArray row = entries.add<JsonArray>();
  row.add(key); row.add("b"); row.add(value);
}

// ---------- Диагностика источников: время ответа, количество бортов, свежесть и ошибки ----------
void handleSourceDiagnosticsApi() {
  JsonDocument doc;
  JsonArray rows = doc["sources"].to<JsonArray>();
  const unsigned long now = millis();
  for (int i = 0; i < SOURCE_DIAG_COUNT; ++i) {
    if (!sourceDiagIsEnabled(i)) continue;   // выключенные источники не выводим: экономим место на странице
    JsonObject row = rows.add<JsonObject>();
    row["name"] = sourceDiagName(i);
    row["enabled"] = sourceDiagIsEnabled(i);
    row["lastResult"] = sourceLastResult[i];
    if (sourceDiagLastSuccessAt[i] != 0)
      row["lastSuccessAgoSec"] = (now - sourceDiagLastSuccessAt[i]) / 1000UL;
    else row["lastSuccessAgoSec"] = nullptr;
    if (sourceDiagLastAttemptAt[i] != 0)
      row["lastAttemptAgoSec"] = (now - sourceDiagLastAttemptAt[i]) / 1000UL;
    else row["lastAttemptAgoSec"] = nullptr;
    row["receivedTotal"] = sourceDiagReceivedTotal[i];
    row["accepted"] = sourceDiagAccepted[i];
    if (sourceDiagLastSuccessAt[i] != 0 && sourceDiagLastFreshAge[i] >= 0)
      row["dataAgeSec"] = sourceDiagLastFreshAge[i] + (now - sourceDiagLastSuccessAt[i]) / 1000.0;
    else row["dataAgeSec"] = nullptr;
    row["httpCode"] = sourceDiagHttpCode[i];
    if (!sourceDiagIsEnabled(i)) row["error"] = tr("Источник выключен", "Source is disabled");
    else if (sourceDiagLastError[i][0]) row["error"] = sourceDiagLastError[i];
    else if (sourceLastResult[i] == 1) row["error"] = "";
    else if (sourceLastResult[i] == -1) row["error"] = tr("Опрос ещё не выполнялся после запуска", "No poll yet since boot");
    else row["error"] = tr("Нет успешного ответа", "No successful response");
  }
  if (cfgFr24RestTestEnabled) {
    JsonObject row = rows.add<JsonObject>();
    row["name"] = "fr24-rest-Test";
    row["enabled"] = true;
    row["testOnly"] = true;
    row["lastResult"] = fr24RestTestStats.lastResult;
    row["lastAttemptAgoSec"] = fr24RestTestStats.lastAttemptAt ? (now - fr24RestTestStats.lastAttemptAt) / 1000UL : 0;
    if (fr24RestTestStats.lastSuccessAt) {
      row["lastSuccessAgoSec"] = (now - fr24RestTestStats.lastSuccessAt) / 1000UL;
    } else {
      row["lastSuccessAgoSec"] = nullptr;
    }
    row["receivedTotal"] = fr24RestTestStats.received;
    row["accepted"] = fr24RestTestStats.validPositions;
    row["httpCode"] = fr24RestTestStats.httpCode;
    row["fields"]["heading"] = fr24RestTestStats.withHeading;
    row["fields"]["altitude"] = fr24RestTestStats.withAltitude;
    row["fields"]["speed"] = fr24RestTestStats.withSpeed;
    row["fields"]["registration"] = fr24RestTestStats.withRegistration;
    row["fields"]["callsign"] = fr24RestTestStats.withCallsign;
    row["fields"]["aircraftModel"] = fr24RestTestStats.withAircraftModel;
    row["fields"]["origin"] = fr24RestTestStats.withOrigin;
    row["fields"]["destination"] = fr24RestTestStats.withDestination;
    row["fields"]["flightNumber"] = fr24RestTestStats.withFlightNumber;
    row["fields"]["radar"] = fr24RestTestStats.withRadar;
    row["error"] = fr24RestTestStats.lastError;
  }
  String output;
  serializeJson(doc, output);
  logHeap("diag json");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", output);
}

// ---------- Выбор самолёта и карточка текущего борта ----------
String makeAircraftPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
    "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>" +
    tr("Самолёты поблизости", "Nearby aircraft") + "</title>";
  h += R"CSS(<style>:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;margin:4px 0 8px}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}p{color:#b4d6c8;line-height:1.45}.small{font-size:13px;color:#9dbdaf}select,button{display:block;width:100%;padding:13px;border:1px solid #477b63;border-radius:10px;background:#06150f;color:#fff;font-size:16px;margin-top:10px}.btn,button.submit{display:block;width:100%;text-align:center;padding:13px;border:0;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700;font-size:16px;cursor:pointer}.submit{background:#ff9b32!important;color:#1b1206!important}.status{padding:12px;border-radius:10px;background:#07160f;border:1px solid #285541;overflow-wrap:anywhere}.detail{display:grid;grid-template-columns:minmax(130px,40%) 1fr;gap:8px;border-bottom:1px solid #285541;padding:9px 0}.detail:last-child{border-bottom:0}.tabs{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin:12px 0}.tabs button{margin:0;padding:9px 4px;font-size:13px;background:#07160f}.tabs button.active{background:#ff9b32;color:#1b1206;font-weight:700}.key{color:#9dbdaf}.value{font-weight:650;overflow-wrap:anywhere}</style></head><body><main>)CSS";
  flushPart(h, stream);
  h += "<a class=\"btn\" href=\"/\">" + tr("← Назад к радару", "← Back to radar") + "</a><h1>" +
       tr("Самолёты поблизости", "Nearby aircraft") + "</h1><p class=\"small\">" +
       tr("Прошивка ", "Firmware ") + String(FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION) + "</p>";
  h += "<div class='card'><h2>" + tr("Карта (Stadia Maps)", "Map (Stadia Maps)") + "</h2>";
  h += "<p class='small'>" + tr("Карту загружает ваш браузер, прибор только передаёт ключ. Ключ берётся в <a href='https://client.stadiamaps.com/' target='_blank' rel='noopener'>личном кабинете Stadia Maps</a>. Бесплатный тариф только для некоммерческого использования.",
          "Your browser loads the map; the device only passes the key. Get the key from your <a href='https://client.stadiamaps.com/' target='_blank' rel='noopener'>Stadia Maps account</a>. The free plan is for non-commercial use only.") + "</p>";
  h += "<form method='POST' action='/stadiasave'><label for='stadiakey'>" + tr("API-ключ Stadia Maps", "Stadia Maps API key") + "</label>";
  h += "<input id='stadiakey' name='stadiakey' type='password' autocomplete='off' placeholder='" + tr("вставьте ключ", "paste the key") + "'>";
  h += "<button class='submit' type='submit'>" + tr("Сохранить ключ", "Save key") + "</button></form>";
  h += "<label for='mapShape'>" + tr("Значок самолётов на карте", "Aircraft icon on map") + "</label><select id='mapShape'><option value='plane'>" + tr("Самолёт", "Plane") + "</option><option value='triangle'>" + tr("Треугольник", "Triangle") + "</option></select>";
  h += "<div id='map' data-key='" + htmlEscape(cfgStadiaKey) + "' data-lat='" + String(cfgCenterLat, 5) + "' data-lon='" + String(cfgCenterLon, 5) + "' style='height:320px;border-radius:12px;margin-top:12px;border:1px solid #285541'></div>";
  h += "<p class='small'>&copy; <a href='https://stadiamaps.com/attribution/'>Stadia Maps</a> &copy; <a href='https://openmaptiles.org/'>OpenMapTiles</a> &copy; <a href='https://www.openstreetmap.org/copyright'>OpenStreetMap</a></p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Выбор самолёта", "Select an aircraft") + "</h2><p>" +
       tr("Список обновляется автоматически. Выберите борт, чтобы просмотреть карточку, затем нажмите кнопку выделения на дисплее.",
          "The list refreshes automatically. Choose an aircraft to preview its details, then press the highlight button.") +
       "</p><div id=\"listStatus\" class=\"status\">" + tr("Загрузка списка…", "Loading aircraft list…") + "</div>";
  h += "<form method=\"post\" action=\"/aircraft/select\"><label for=\"aircraftSelect\">" +
       tr("Самые близкие самолёты в текущем масштабе", "Closest aircraft in the current radar range") +
       "</label><select id=\"aircraftSelect\" name=\"icao\"><option value=\"\">" +
       tr("Не выделять самолёт", "Do not highlight an aircraft") + "</option></select><label class=\"ck\"><input type=\"checkbox\" name=\"trksel\" value=\"1\"" + String(cfgTrackSelected ? " checked" : "") + "> " +
       tr("Отслеживать только выбранный самолёт: на радаре нет других, масштаб растёт, пока он на экране", "Track only the selected aircraft: no other aircraft on radar; the scale grows while it is on screen") + "</label><button class=\"submit\" type=\"submit\">" +
       tr("Выделить на дисплее", "Highlight on display") + "</button></form>";
  h += "<p class=\"small\">" + tr("Выделение сохраняется после перезагрузки. Чтобы снять его, выберите «Не выделять самолёт» и сохраните.",
                                            "The selection persists after reboot. To clear it, choose ‘Do not highlight an aircraft’ and save.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\" id=\"detailsCard\" hidden><h2>" + tr("Карточка самолёта", "Aircraft details") + "</h2>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Позывной", "Callsign") + "</div><div class=\"value\" id=\"dCall\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Маршрут (откуда — куда)", "Route (from — to)") + "</div><div class=\"value\" id=\"dRoute\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Авиакомпания", "Airline") + "</div><div class=\"value\" id=\"dAirline\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Номер рейса", "Flight number") + "</div><div class=\"value\" id=\"dFlightNumber\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Регистрация", "Registration") + "</div><div class=\"value\" id=\"dRegistration\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Тип самолёта", "Aircraft type") + "</div><div class=\"value\" id=\"dAircraftType\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Страна авиакомпании", "Airline country") + "</div><div class=\"value\" id=\"dCountry\">—</div></div>";
  h += "<div class=\"detail\" id=\"dIcaoRow\"><div class=\"key\">ICAO</div><div class=\"value\" id=\"dIcao\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Источник", "Source") + "</div><div class=\"value\" id=\"dSource\">—</div></div>";
  h += "<div class=\"detail\" id=\"dFr24IdRow\"><div class=\"key\">FR24 ID</div><div class=\"value\" id=\"dFr24Id\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Расстояние от центра", "Distance from center") + "</div><div class=\"value\" id=\"dDistance\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Высота", "Altitude") + "</div><div class=\"value\" id=\"dAltitude\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Скорость", "Speed") + "</div><div class=\"value\" id=\"dSpeed\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Курс", "Heading") + "</div><div class=\"value\" id=\"dTrack\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Вертикальная скорость", "Vertical speed") + "</div><div class=\"value\" id=\"dVertical\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Статус рейса", "Flight status") + "</div><div class=\"value\" id=\"dStatus\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Положение", "Position") + "</div><div class=\"value\" id=\"dPosition\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Состояние", "On ground") + "</div><div class=\"value\" id=\"dGround\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Возраст позиции", "Position age") + "</div><div class=\"value\" id=\"dAge\">—</div></div></div>";
  flushPart(h, stream);
  h += "<div class=\"card\" id=\"referenceCard\" hidden><h2>" + tr("Справочник самолёта", "Aircraft reference") + "</h2><div class=\"status\" id=\"dRefStatus\">" + tr("Справочные данные ещё не загружены.", "Reference data has not been loaded yet.") + "</div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Тип самолёта", "Aircraft type") + "</div><div class=\"value\" id=\"dRefType\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Код типа ICAO", "ICAO type code") + "</div><div class=\"value\" id=\"dRefIcaoType\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Производитель", "Manufacturer") + "</div><div class=\"value\" id=\"dRefManufacturer\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Регистрация", "Registration") + "</div><div class=\"value\" id=\"dRefRegistration\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Страна регистрации", "Registration country") + "</div><div class=\"value\" id=\"dRefCountry\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Владелец по справочнику", "Registered owner") + "</div><div class=\"value\" id=\"dRefOwner\">—</div></div>";
  h += "<div class=\"detail\"><div class=\"key\">" + tr("Код оператора", "Operator flag code") + "</div><div class=\"value\" id=\"dRefOperatorCode\">—</div></div>";
  h += "<p class=\"small\" id=\"dRefCacheMeta\"></p><button type=\"button\" class=\"submit\" id=\"refreshReferenceBtn\">" + tr("Забыть кэш и обновить справочник", "Clear cache and refresh reference") + "</button><p class=\"small\">" + tr("Сведения справочника хранятся в этом браузере до 30 дней. Маршрут рейса в этот кэш не записывается.", "Reference data is cached in this browser for up to 30 days. Flight routes are not stored in this cache.") + "</p></div>";
  h += "<style>.leaflet-tooltip.stadia-tip{background:#07120f;color:#e5fff5;border:1px solid #285541;font:12px system-ui;padding:2px 5px;border-radius:6px;white-space:nowrap}.leaflet-tooltip.stadia-sel{color:#65ffb4;border-color:#65ffb4}.leaflet-tooltip.stadia-tip::before{display:none}</style><link rel='stylesheet' href='https://cdnjs.cloudflare.com/ajax/libs/leaflet/1.9.4/leaflet.min.css'><script async src='https://cdnjs.cloudflare.com/ajax/libs/leaflet/1.9.4/leaflet.min.js'></script>";
  flushPart(h, stream);
  static const char kAircraftJs[] PROGMEM = R"JS(<script>
const sel=document.getElementById('aircraftSelect');const statusEl=document.getElementById('listStatus');const card=document.getElementById('detailsCard');const refCard=document.getElementById('referenceCard');const refStatusEl=document.getElementById('dRefStatus');const refMetaEl=document.getElementById('dRefCacheMeta');const refRefreshBtn=document.getElementById('refreshReferenceBtn');let loaded=[];let initialized=false;
const tr=(ru,en)=>document.documentElement.lang==='en'?en:ru;
function setText(id,value){document.getElementById(id).textContent=value;}
const REF_CACHE_KEY='flightRadarDClock.aircraftReference.v1';const REF_TTL_MS=30*24*60*60*1000;const REF_NEGATIVE_TTL_MS=6*60*60*1000;const REF_ERROR_TTL_MS=2*60*1000;const REF_MAX_ENTRIES=150;let referenceMemoryCache={};let refDisplayedIcao='';let refLookupQueue=Promise.resolve();let refLookupPending=new Set();let lastRefRequestAt=0;let lastManualRefRefreshAt=0;
function readRefCache(){try{const raw=localStorage.getItem(REF_CACHE_KEY);if(raw){const parsed=JSON.parse(raw);if(parsed&&typeof parsed==='object'&&!Array.isArray(parsed)){referenceMemoryCache=parsed;return parsed;}}}catch(e){}return referenceMemoryCache;}
function writeRefCache(cache){referenceMemoryCache=cache;try{localStorage.setItem(REF_CACHE_KEY,JSON.stringify(cache));}catch(e){/* Use the in-memory cache if browser storage is disabled. */}}
function getRefCacheRecord(icao){const cache=readRefCache();const rec=cache[icao];if(!rec)return null;if(!Number.isFinite(Number(rec.expiresAt))||Number(rec.expiresAt)<=Date.now()){delete cache[icao];writeRefCache(cache);return null;}return rec;}
function saveRefCacheRecord(icao,status,aircraft,ttl){const cache=readRefCache();const now=Date.now();cache[icao]={status:status,cachedAt:now,expiresAt:now+ttl,aircraft:aircraft||null};for(const key of Object.keys(cache)){const r=cache[key];if(!r||!Number.isFinite(Number(r.expiresAt))||Number(r.expiresAt)<=now)delete cache[key];}const keys=Object.keys(cache).sort((a,b)=>(Number(cache[b].cachedAt)||0)-(Number(cache[a].cachedAt)||0));for(const key of keys.slice(REF_MAX_ENTRIES))delete cache[key];writeRefCache(cache);return cache[icao]||null;}
function refText(value){return value&&String(value).trim()?String(value).trim():tr('Нет данных','No data');}
function clearRefFields(){for(const id of ['dRefType','dRefIcaoType','dRefManufacturer','dRefRegistration','dRefCountry','dRefOwner','dRefOperatorCode'])setText(id,'—');}
function renderRefRecord(icao,rec,fromCache){if(icao!==refDisplayedIcao)return;refCard.hidden=false;clearRefFields();const a=rec&&rec.aircraft?rec.aircraft:null;if(rec&&rec.status==='ok'&&a){setText('dRefType',refText(a.type));setText('dRefIcaoType',refText(a.icaoType));setText('dRefManufacturer',refText(a.manufacturer));setText('dRefRegistration',refText(a.registration));let country=refText(a.country);if(a.countryIso)country+=(a.country&&a.countryIso?' ('+a.countryIso+')':(!a.country?' ('+a.countryIso+')':''));setText('dRefCountry',country);setText('dRefOwner',refText(a.owner));setText('dRefOperatorCode',refText(a.operatorCode));refStatusEl.textContent=fromCache?tr('Сведения загружены из локального кэша браузера.','Loaded from this browser’s local cache.'):tr('Сведения получены из бесплатного справочника adsbdb.','Retrieved from the free adsbdb reference database.');refMetaEl.textContent=tr('Сохранено: ','Cached: ')+new Date(rec.cachedAt).toLocaleString()+' · '+tr('обновление после: ','refresh after: ')+new Date(rec.expiresAt).toLocaleString()+' · ICAO '+icao.toUpperCase();}else if(rec&&rec.status==='not_found'){refStatusEl.textContent=tr('Самолёт не найден в справочнике.','Aircraft was not found in the reference database.');refMetaEl.textContent=tr('Проверено: ','Checked: ')+new Date(rec.cachedAt).toLocaleString()+' · '+tr('повторная проверка после: ','retry after: ')+new Date(rec.expiresAt).toLocaleString();}else if(rec&&rec.status==='error'){refStatusEl.textContent=tr('Справочник временно недоступен. Сохранённые сведения не изменены.','Reference service is temporarily unavailable. Saved reference information was not changed.');refMetaEl.textContent=tr('Последняя попытка: ','Last attempt: ')+new Date(rec.cachedAt).toLocaleString()+' · '+tr('следующая попытка после: ','next attempt after: ')+new Date(rec.expiresAt).toLocaleString();}else{refStatusEl.textContent=tr('Получение справочных данных…','Loading reference data…');refMetaEl.textContent=tr('Запрос выполняется только для выбранного борта.','A lookup is made only for the selected aircraft.');}}
function queueRefLookup(icao,force){if(!/^[0-9a-f]{6}$/i.test(icao))return;if(refLookupPending.has(icao))return;if(!force){const cached=getRefCacheRecord(icao);if(cached){renderRefRecord(icao,cached,true);return;}}refLookupPending.add(icao);refCard.hidden=false;refStatusEl.textContent=tr('Получение сведений из бесплатного справочника…','Looking up the free aircraft reference…');refMetaEl.textContent=tr('Запрос выполняется только при выборе самолёта; повторные открытия используют кэш.','Lookups are made only when an aircraft is selected; repeat views use the cache.');refRefreshBtn.disabled=true;refLookupQueue=refLookupQueue.then(async()=>{try{const wait=Math.max(0,1300-(Date.now()-lastRefRequestAt));if(wait)await new Promise(resolve=>setTimeout(resolve,wait));if(refDisplayedIcao!==icao)return;const latest=force?null:getRefCacheRecord(icao);if(latest){renderRefRecord(icao,latest,true);return;}lastRefRequestAt=Date.now();const controller=new AbortController();const timeout=setTimeout(()=>controller.abort(),8000);let response;try{response=await fetch('https://api.adsbdb.com/v0/aircraft/'+encodeURIComponent(icao.toUpperCase()),{cache:'no-store',mode:'cors',signal:controller.signal});}finally{clearTimeout(timeout);}if(response.status===404){const rec=saveRefCacheRecord(icao,'not_found',null,REF_NEGATIVE_TTL_MS);renderRefRecord(icao,rec,false);return;}if(!response.ok){const ttl=response.status===429?5*60*1000:REF_ERROR_TTL_MS;const rec=saveRefCacheRecord(icao,'error',null,ttl);renderRefRecord(icao,rec,false);return;}const data=await response.json();const raw=data&&data.response&&data.response.aircraft;if(!raw){const rec=saveRefCacheRecord(icao,'not_found',null,REF_NEGATIVE_TTL_MS);renderRefRecord(icao,rec,false);return;}const aircraftRef={type:raw.type||'',icaoType:raw.icao_type||'',manufacturer:raw.manufacturer||'',registration:raw.registration||'',country:raw.registered_owner_country_name||'',countryIso:raw.registered_owner_country_iso_name||'',operatorCode:raw.registered_owner_operator_flag_code||'',owner:raw.registered_owner||''};if(!Object.values(aircraftRef).some(v=>String(v).trim())){const rec=saveRefCacheRecord(icao,'not_found',null,REF_NEGATIVE_TTL_MS);renderRefRecord(icao,rec,false);return;}const rec=saveRefCacheRecord(icao,'ok',aircraftRef,REF_TTL_MS);renderRefRecord(icao,rec,false);}catch(e){const rec=saveRefCacheRecord(icao,'error',null,REF_ERROR_TTL_MS);renderRefRecord(icao,rec,false);}finally{refLookupPending.delete(icao);refRefreshBtn.disabled=false;}}).catch(()=>{refLookupPending.delete(icao);refRefreshBtn.disabled=false;});}
function refreshRefDetails(){const icao=refDisplayedIcao;if(!icao)return;const now=Date.now();if(refLookupPending.has(icao))return;if(now-lastManualRefRefreshAt<30000){refStatusEl.textContent=tr('Подождите 30 секунд перед следующим ручным запросом.','Please wait 30 seconds before another manual lookup.');return;}lastManualRefRefreshAt=now;const cache=readRefCache();delete cache[icao];writeRefCache(cache);queueRefLookup(icao,true);}
let selectedRouteIcao='',selectedRoute='',selectedCountry='',selectedAirline='';
const routeBrowserCache=new Map(),routeBrowserPending=new Set();
function applyBrowserRoute(a,result){if(!a||sel.value!==a.icao)return;selectedRouteIcao=a.icao;selectedRoute=result.route||'';selectedCountry=result.country||'';selectedAirline=result.airline||'';const frRoute=[a.originName||a.originCode,a.destinationName||a.destinationCode].filter(Boolean).join(' → ');setText('dRoute',selectedRoute||frRoute||tr('Нет данных','No data'));setText('dCountry',selectedCountry?(flagOf(selectedCountry)+' '+selectedCountry):tr('Нет данных','No data'));setText('dAirline',selectedAirline||a.airlineName||tr('Нет данных','No data'));}
function queueBrowserRoute(a){const icao=String(a.icao||'');const cs=String(a.callsign||'').replace(/[^a-z0-9]/gi,'').toUpperCase();if(!icao||cs.length<3||cs.length>8)return;const cached=routeBrowserCache.get(cs);if(cached){applyBrowserRoute(a,cached);return;}if(routeBrowserPending.has(cs))return;routeBrowserPending.add(cs);const controller=new AbortController();const timeout=setTimeout(()=>controller.abort(),5000);fetch('https://api.adsbdb.com/v0/callsign/'+encodeURIComponent(cs),{cache:'no-store',mode:'cors',signal:controller.signal}).then(r=>{if(!r.ok)throw new Error('HTTP '+r.status);return r.json();}).then(data=>{const fr=data&&data.response&&data.response.flightroute;if(!fr)throw new Error('No route');const code=ap=>{if(!ap)return '';const iata=ap.iata_code||'',icaoCode=ap.icao_code||'',city=ap.municipality||'';const c=iata.length===3?iata:icaoCode;return c?(city?c+', '+city:c):'';};const origin=code(fr.origin),destination=code(fr.destination),al=fr.airline||{};const route=origin&&destination?origin+' → '+destination:'';const airline=[al.name||'',al.iata||'',al.icao||''].filter(Boolean).join(' · ');const result={route,country:al.country_iso||'',airline};routeBrowserCache.set(cs,result);applyBrowserRoute(a,result);}).catch(()=>{}).finally(()=>{clearTimeout(timeout);routeBrowserPending.delete(cs);});}
function flagOf(cc){if(!/^[A-Z]{2}$/.test(cc))return '';return String.fromCodePoint(0x1F1E6+cc.charCodeAt(0)-65,0x1F1E6+cc.charCodeAt(1)-65);}function updateDetails(){const a=loaded.find(x=>x.icao===sel.value);if(!a){card.hidden=true;refCard.hidden=true;refDisplayedIcao='';return;}card.hidden=false;const frRoute=[a.originName||a.originCode,a.destinationName||a.destinationCode].filter(Boolean).join(' → ');setText('dRoute',a.icao===selectedRouteIcao&&selectedRoute?selectedRoute:(frRoute||tr('Нет данных','No data')));setText('dCountry',a.icao===selectedRouteIcao&&selectedCountry?(flagOf(selectedCountry)+' '+selectedCountry):tr('Нет данных','No data'));setText('dAirline',a.icao===selectedRouteIcao&&selectedAirline?selectedAirline:(a.airlineName||tr('Нет данных','No data')));setText('dCall',a.callsign||tr('Нет позывного','No callsign'));setText('dIcao',a.hex||'—');document.getElementById('dIcaoRow').hidden=a.source==='FR24 Live Feed';setText('dSource',a.source||'—');document.getElementById('dFr24IdRow').hidden=a.source==='FR24 Live Feed';setText('dFr24Id',a.fr24Id||tr('Нет данных','No data'));setText('dFlightNumber',a.flightNumber||tr('Источник не передал данные','Not provided by source'));setText('dRegistration',a.registration||tr('Источник не передал данные','Not provided by source'));setText('dAircraftType',a.type||tr('Источник не передал данные','Not provided by source'));setText('dPosition',Number(a.lat).toFixed(5)+', '+Number(a.lon).toFixed(5));setText('dGround',a.onGround===true?tr('На земле','On ground'):(a.onGround===false?tr('В воздухе','Airborne'):tr('Нет данных','No data')));setText('dAge',typeof a.ageS==='number'?Math.round(a.ageS)+' '+tr('с назад','s ago'):tr('Нет данных','No data'));setText('dDistance',a.distanceKm.toFixed(1)+' '+tr('км','km')+' / '+(a.distanceKm/1.852).toFixed(1)+' nm');setText('dAltitude',a.altitudeM===null?tr('Нет данных','Not available'):Math.round(a.altitudeM)+' m / '+Math.round(a.altitudeM*3.28084)+' ft');setText('dSpeed',a.speedMps===null?tr('Нет данных','No data'):(Math.round(a.speedMps*3.6)+' '+tr('км/ч','km/h')+' / '+Math.round(a.speedMps*1.943844)+' kt'));setText('dTrack',a.track===null?tr('Нет данных','No data'):Math.round(a.track)+'°');setText('dVertical',a.verticalSpeedMps===null?tr('Источник не передал данные','Not provided by source'):(a.verticalSpeedMps>0?'+':'')+a.verticalSpeedMps.toFixed(1)+' m/s / '+Math.round(a.verticalSpeedMps*196.8504)+' ft/min');setText('dStatus',a.flightStatus||tr('Нет данных','No data'));const icao=String(a.hex||'').toLowerCase();if(icao!==refDisplayedIcao){refDisplayedIcao=icao;refCard.hidden=false;clearRefFields();}const cached=getRefCacheRecord(icao);if(cached)renderRefRecord(icao,cached,true);else queueRefLookup(icao,false);queueBrowserRoute(a);}
let aircraftRefreshInFlight=false,aircraftRefreshTimer=null,lastAircraftRefreshOk=false;
async function refreshAircraft(){
  if(aircraftRefreshInFlight)return;
  aircraftRefreshInFlight=true;
  const controller=new AbortController();
  aircraftRefreshTimer=setTimeout(()=>controller.abort(),5000);
  try{
    const response=await fetch('/api/aircraft?t='+Date.now(),{cache:'no-store',signal:controller.signal});
    if(!response.ok)throw new Error('HTTP '+response.status);
    const data=await response.json();
    if(!data||!Array.isArray(data.aircraft))throw new Error('Invalid aircraft response');

    // Сначала полностью обновляем список из данных самого прибора.
    const nextAircraft=data.aircraft;
    const previous=initialized?sel.value:(data.selected||'');
    const options=document.createDocumentFragment();
    const none=document.createElement('option');
    none.value='';
    none.textContent=tr('Не выделять самолёт','Do not highlight an aircraft');
    options.appendChild(none);
    if(data.selected&&!nextAircraft.some(a=>String(a.icao)===String(data.selected))){
      const stale=document.createElement('option');
      stale.value=data.selected;
      stale.textContent=data.selected+' — '+(data.selectedOutOfRange?tr('вне текущего масштаба','outside current range'):tr('нет свежих данных','no current data'));
      options.appendChild(stale);
    }
    for(const a of nextAircraft){
      if(!a||a.icao===undefined||a.icao===null)continue;
      const option=document.createElement('option');
      option.value=String(a.icao);
      const callsign=a.callsign||tr('без позывного','no callsign');
      option.textContent=callsign+' · '+String(a.icao)+' · '+Number(a.distanceKm||0).toFixed(1)+' '+tr('км','km');
      options.appendChild(option);
    }
    loaded=nextAircraft;
    sel.replaceChildren(options);
    if(previous&&Array.from(sel.options).some(o=>o.value===String(previous)))sel.value=String(previous);
    else sel.value='';
    lblMask=typeof data.labelMask==='number'?data.labelMask:3;
    lblAvi=data.labelUnits===1;
    lblType=data.showType===true;
    initialized=true;
    lastAircraftRefreshOk=true;
    statusEl.textContent=tr('Бортов в радиусе: ','Aircraft in range: ')+(data.total===undefined?loaded.length:data.total)+' · '+tr('показаны ближайшие до 40','showing up to 40 nearest')+' · '+tr('обновление каждые 15 секунд','refresh every 15 seconds');

    // Карта и карточка — дополнительные представления. Их ошибки не должны
    // отменять уже показанный список самолётов.
    try{updateStadiaAircraft(loaded);}catch(mapError){console.error('Aircraft map update failed:',mapError);}
    try{updateDetails();}catch(detailsError){console.error('Aircraft details update failed:',detailsError);}
  }catch(error){
    console.error('Aircraft list update failed:',error);
    lastAircraftRefreshOk=false;
    statusEl.textContent=loaded.length?tr('Не удалось обновить список — показаны последние полученные данные.','Update failed — showing the last successfully received aircraft list.'):tr('Не удалось получить список. Повторная попытка через 5 секунд.','Could not load aircraft list. Retrying in 5 seconds.');
  }finally{
    clearTimeout(aircraftRefreshTimer);
    aircraftRefreshTimer=null;
    aircraftRefreshInFlight=false;
  }
}
let stadiaMap=null,stadiaLayer=null;
function initStadiaMap(){const el=document.getElementById('map');if(!el)return;const key=el.dataset.key||'';if(!key)el.style.background='#8d9095';if(typeof L==='undefined')return;const lat=parseFloat(el.dataset.lat)||54.9,lon=parseFloat(el.dataset.lon)||20.6;stadiaMap=L.map(el).setView([lat,lon],7);if(key)L.tileLayer('https://tiles.stadiamaps.com/tiles/alidade_smooth/{z}/{x}/{y}{r}.png?api_key='+encodeURIComponent(key),{maxZoom:20,attribution:'&copy; <a href="https://stadiamaps.com/attribution/">Stadia Maps</a> &copy; <a href="https://openmaptiles.org/">OpenMapTiles</a> &copy; <a href="https://www.openstreetmap.org/copyright">OpenStreetMap</a>'}).addTo(stadiaMap);L.circleMarker([lat,lon],{radius:6,color:'#65ffb4',fillColor:'#65ffb4',fillOpacity:1}).addTo(stadiaMap);stadiaLayer=L.layerGroup().addTo(stadiaMap);}
const PLANE_PATH='M12 2 L13.5 9 L22 14 L22 16 L13.5 13.5 L13.5 19 L16 21 L16 22.5 L12 21.5 L8 22.5 L8 21 L10.5 19 L10.5 13.5 L2 16 L2 14 L10.5 9 Z';
const TRI_PATH='M12 2 L21 21 L12 17 L3 21 Z';
function mapShape(){try{return localStorage.getItem('flightRadarDClock.mapShape')||'plane';}catch(e){return 'plane';}}
function setMapShape(v){try{localStorage.setItem('flightRadarDClock.mapShape',v);}catch(e){}}
function aircraftIcon(a,isSel){const size=isSel?30:22;const color=isSel?'#65ffb4':'#ff9b32';const path=mapShape()==='triangle'?TRI_PATH:PLANE_PATH;const rot=Number(a.track)||0;return L.divIcon({className:'',iconSize:[size,size],iconAnchor:[size/2,size/2],html:'<svg width="'+size+'" height="'+size+'" viewBox="0 0 24 24" style="transform:rotate('+rot+'deg);display:block"><path d="'+path+'" fill="'+color+'" stroke="#07120f" stroke-width="0.8"/></svg>'});}
let lblMask=3,lblAvi=false,lblType=false;
function escHtml(t){return String(t).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'})[c]);}
function aircraftLabelLines(a){const out=[];const m=lblMask;if(m&1){let cs=String(a.callsign||'').trim();if(!cs)cs='NO CALLSIGN';if(cs.length>10)cs=cs.substring(0,10);out.push(cs);}if((m&2)&&typeof a.altitudeM==='number'){out.push(lblAvi?'FL'+String(Math.round(a.altitudeM*3.28084/100)).padStart(3,'0'):(a.altitudeM/1000).toFixed(1)+'km');}if((m&4)&&typeof a.speedMps==='number'){out.push(lblAvi?Math.round(a.speedMps*1.943844)+'kt':Math.round(a.speedMps*3.6)+'km/h');}if(m&8){out.push('HDG '+Math.round(Number(a.track)||0));}if((m&16)&&typeof a.distanceKm==='number'){out.push(lblAvi?Math.round(a.distanceKm/1.852)+'nm':Math.round(a.distanceKm)+'km');}if((m&32)&&a.hex){out.push(String(a.hex).toUpperCase());}if(a.type&&(lblType||String(a.icao||'')===sel.value)){out.push(String(a.type).toUpperCase());}return out;}
function updateStadiaAircraft(list){if(!stadiaMap||!stadiaLayer)return;stadiaLayer.clearLayers();const selIcao=sel.value;(list||[]).forEach(a=>{if(typeof a.lat==='number'&&typeof a.lon==='number'){const isSel=a.icao===selIcao;const lines=aircraftLabelLines(a);const mk=L.marker([a.lat,a.lon],{icon:aircraftIcon(a,isSel),keyboard:false});if(lines.length){mk.bindTooltip(lines.map(escHtml).join('<br>'),{permanent:true,direction:'right',offset:[14,0],className:'stadia-tip'+(isSel?' stadia-sel':'')});}mk.on('click',()=>selectAircraftOnDevice(a.icao));mk.addTo(stadiaLayer);}});}
function selectAircraftOnDevice(icao){const cur=sel.value;const next=(cur===icao)?'':icao;sel.value=next;updateDetails();updateStadiaAircraft(loaded);const tk=document.querySelector('input[name=trksel]');const body=new URLSearchParams();body.set('icao',next);if(tk&&tk.checked)body.set('trksel','1');statusEl.textContent=tr('Отправляю выбор на прибор…','Sending selection to device…');fetch('/aircraft/select',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body.toString()}).then(()=>{statusEl.textContent=next?tr('Борт выделен на приборе.','Aircraft highlighted on device.'):tr('Выделение снято.','Highlight cleared.');refreshAircraft();}).catch(()=>{statusEl.textContent=tr('Не удалось отправить выбор на прибор.','Could not send selection to device.');});}
window.addEventListener('load',initStadiaMap);
(function(){const shapeEl=document.getElementById('mapShape');if(shapeEl){shapeEl.value=mapShape();shapeEl.addEventListener('change',()=>{setMapShape(shapeEl.value);updateStadiaAircraft(loaded);});}sel.addEventListener('change',()=>updateStadiaAircraft(loaded));})();
sel.addEventListener('change',updateDetails);refRefreshBtn.addEventListener('click',refreshRefDetails);refreshAircraft();setInterval(()=>{if(document.visibilityState==='visible')refreshAircraft();},15000);setInterval(()=>{if(document.visibilityState==='visible'&&!lastAircraftRefreshOk&&!aircraftRefreshInFlight)refreshAircraft();},5000);
</script></main></body></html>)JS";
  if (stream) { server.sendContent_P(kAircraftJs); return String(); }
  h += kAircraftJs;
  return h;
}

void handleStadiaSave() {
  String key = server.arg("stadiakey");
  key.trim();
  preferences.begin("deskradar", false);
  preferences.putString("stadiakey", key);
  preferences.end();
  cfgStadiaKey = key;
  server.sendHeader("Location", "/aircraft");
  server.send(303, "text/plain", "");
}

void handleAircraftPage() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");
  makeAircraftPage(true);
  server.sendContent("");
}
void handleGroundFilterSave() {
  cfgHideGroundAircraft = server.hasArg("hidegnd") && server.arg("hidegnd") == "1";
  cfgHideSpeedBelowKmh = server.hasArg("hidespd") ? constrain(server.arg("hidespd").toInt(), 0, 300) : cfgHideSpeedBelowKmh;
  preferences.begin("deskradar", false);
  preferences.putBool("hidegnd", cfgHideGroundAircraft);
  preferences.putInt("hidespd", cfgHideSpeedBelowKmh);
  preferences.end();
  server.sendHeader("Location", "/aircraft");
  server.send(303, "text/plain", "");
}

void addAircraftApiRow(JsonArray list, const Aircraft& a, double dist) {
  JsonObject row = list.add<JsonObject>();
  row["icao"] = a.icao[0] ? a.icao : a.fr24Id;   // ключ выбора: ICAO или fr24Id
  row["hex"] = a.icao;
  if (a.aircraftType[0]) row["type"] = a.aircraftType;
  String callsign = String(a.callsign); callsign.trim();
  row["callsign"] = callsign;
  row["source"] = (a.source == 'O') ? "OpenSky" : (a.source == 'A') ? "adsb.fi" :
                  (a.source == 'P') ? "airplanes.live" : (a.source == 'L') ? "adsb.lol" :
                  (a.source == 'N') ? "adsb.one" : (a.source == 'F') ? "Flightradar24" : (a.source == 'V') ? "FlyItalyADSB" :
                  (a.source == 'S') ? "FR24 Standard API" : (a.source == 'T') ? "fr24-rest-Test" : (a.source == 'W') ? "FR24 Live Feed" : "Unknown";
  row["distanceKm"] = dist;
  row["lat"] = a.lat;
  row["lon"] = a.lon;
  if (a.positionAgeKnown || a.source != 'W') row["ageS"] = (uint32_t)(millis() - a.positionAt) / 1000.0; else row["ageS"] = nullptr;
  if (a.altitudeM >= 0) row["altitudeM"] = a.altitudeM; else row["altitudeM"] = nullptr;
  if (a.speedMps >= 0) row["speedMps"] = a.speedMps; else row["speedMps"] = nullptr;
  row["fr24Id"] = a.fr24Id;
  if (a.registration[0]) row["registration"] = a.registration;
   if (a.airlineName[0]) row["airlineName"] = a.airlineName;
  if (a.originName[0]) row["originName"] = a.originName;
  if (a.destinationName[0]) row["destinationName"] = a.destinationName;
  if (a.originCode[0]) row["originCode"] = a.originCode;
  if (a.destinationCode[0]) row["destinationCode"] = a.destinationCode;
  if (a.flightNumber[0]) row["flightNumber"] = a.flightNumber;
  if (a.flightStatus[0]) row["flightStatus"] = a.flightStatus;
  if (a.onGroundKnown) row["onGround"] = a.onGround; else row["onGround"] = nullptr;
  if (a.trackKnown) row["track"] = a.track; else row["track"] = nullptr;
  if (isfinite(a.verticalSpeedMps)) row["verticalSpeedMps"] = a.verticalSpeedMps;
  else row["verticalSpeedMps"] = nullptr;
}

// ---- Маршрут борта (adsbdb, /v0/callsign): откуда — куда. Кэш в памяти: 16 позывных, 6 часов, таймаут 3 с ----
struct RouteCacheEntry { char callsign[12]; char route[120]; char country[4]; char airline[64]; unsigned long at; bool valid; };
RouteCacheEntry gRouteCache[16];
int gRouteCacheNext = 0;

// Код аэропорта и город: "LHR, London". Если города нет — только код.
String routeAirportCode(JsonVariantConst ap) {
  const char* iata = ap["iata_code"] | "";
  const char* icao = ap["icao_code"] | "";
  const char* code = strlen(iata) == 3 ? iata : icao;
  const char* city = ap["municipality"] | "";
  if (strlen(city) == 0) return String(code);
  return String(code) + ", " + String(city);
}

// Возвращает "LHR → JFK" или пустую строку (маршрут неизвестен или сервис недоступен).
// Резервное определение авиакомпании по трёхбуквенному ICAO-коду позывного.
bool fetchAirlineByCode(const String& code, String& airlineOut, String& countryOut) {
  if (code.length() != 3) return false;
  WiFiClientSecure secure;
  secure.setInsecure();
  HTTPClient http;
  if (!http.begin(secure, String("https://api.adsbdb.com/v0/airline/") + code)) return false;
  http.setTimeout(3000);
  http.setConnectTimeout(3000);
  const int codeHttp = http.GET();
  bool found = false;
  if (codeHttp == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getStream())) {
      JsonArrayConst rows = doc["response"].as<JsonArrayConst>();
      for (JsonObjectConst row : rows) {
        const char* icao = row["icao"] | "";
        if (String(icao).equalsIgnoreCase(code)) {
          airlineOut = String(row["name"] | "");
          countryOut = String(row["country_iso"] | "");
          found = airlineOut.length() > 0;
          break;
        }
      }
      if (!found && !rows.isNull() && rows.size() > 0) {
        JsonObjectConst row = rows[0];
        airlineOut = String(row["name"] | "");
        countryOut = String(row["country_iso"] | "");
        found = airlineOut.length() > 0;
      }
    }
  }
  http.end();
  return found;
}

String fetchRouteText(const char* rawCallsign, String& countryOut, String& airlineOut) {
  String cs;
  for (const char* c = rawCallsign; *c; ++c) {
    if (isalnum((unsigned char)*c)) cs += (char)toupper((unsigned char)*c);
  }
  if (cs.length() < 3 || cs.length() > 8) return "";
  const unsigned long now = millis();
  for (int i = 0; i < 16; ++i) {
    const RouteCacheEntry& e = gRouteCache[i];
    const bool hasCachedData = e.route[0] || e.airline[0] || e.country[0];
    const unsigned long cacheTtl = hasCachedData ? 6UL * 3600UL * 1000UL : 2UL * 60UL * 1000UL;
    if (e.valid && strcmp(e.callsign, cs.c_str()) == 0 && (unsigned long)(now - e.at) < cacheTtl) {
      countryOut = String(e.country);
      airlineOut = String(e.airline);
      return String(e.route);
    }
  }
  String out;
  String country;
  String airline;
  WiFiClientSecure secure;
  secure.setInsecure();
  HTTPClient http;
  if (http.begin(secure, String("https://api.adsbdb.com/v0/callsign/") + cs)) {
    http.setTimeout(5000);
    http.setConnectTimeout(4000);
    if (http.GET() == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, http.getStream())) {
        JsonObjectConst fr = doc["response"]["flightroute"];
        String o = routeAirportCode(fr["origin"]);
        String d = routeAirportCode(fr["destination"]);
        if (o.length() && d.length()) out = o + " → " + d;
        JsonObjectConst airlineObj = fr["airline"];
        const char* airlineName = airlineObj["name"] | "";
        const char* airlineIata = airlineObj["iata"] | "";
        const char* airlineIcao = airlineObj["icao"] | "";
        airline = airlineName;
        if (strlen(airlineIata) == 2 || strlen(airlineIcao) == 3) {
          if (airline.length()) airline += " · ";
          if (strlen(airlineIata) == 2) airline += String(airlineIata);
          if (strlen(airlineIata) == 2 && strlen(airlineIcao) == 3) airline += " / ";
          if (strlen(airlineIcao) == 3) airline += String(airlineIcao);
        }
        const char* iso = airlineObj["country_iso"] | "";
        if (strlen(iso) == 2) country = String(iso);
      }
    }
    http.end();
  }
  // Если маршрутная база не знает рейс, пробуем определить перевозчика по ICAO-префиксу.
  if ((airline.length() == 0 || country.length() == 0) && cs.length() >= 4) {
    String airlineByCode, countryByCode;
    if (fetchAirlineByCode(cs.substring(0, 3), airlineByCode, countryByCode)) {
      if (airline.length() == 0) airline = airlineByCode;
      if (country.length() == 0) country = countryByCode;
    }
  }
  RouteCacheEntry& slot = gRouteCache[gRouteCacheNext];
  gRouteCacheNext = (gRouteCacheNext + 1) % 16;
  strncpy(slot.callsign, cs.c_str(), sizeof(slot.callsign) - 1);
  slot.callsign[sizeof(slot.callsign) - 1] = 0;
  strncpy(slot.route, out.c_str(), sizeof(slot.route) - 1);
  slot.route[sizeof(slot.route) - 1] = 0;
  strncpy(slot.country, country.c_str(), sizeof(slot.country) - 1);
  slot.country[sizeof(slot.country) - 1] = 0;
  strncpy(slot.airline, airline.c_str(), sizeof(slot.airline) - 1);
  slot.airline[sizeof(slot.airline) - 1] = 0;
  countryOut = country;
  airlineOut = airline;
  slot.at = now;
  slot.valid = true;
  return out;
}

void handleAircraftApi() {
  JsonDocument doc;
  doc["selected"] = cfgSelectedAircraftIcao;
  doc["labelMask"] = cfgLabelMask;
  doc["showType"] = cfgShowAircraftType;
  doc["showFlightNumber"] = cfgShowFlightNumber;
  doc["labelUnits"] = cfgLabelUnits;
  doc["hideGroundAircraft"] = cfgHideGroundAircraft;
  doc["hideSpeedBelowKmh"] = cfgHideSpeedBelowKmh;
  JsonArray list = doc["aircraft"].to<JsonArray>();
  int indexes[MAX_AIRCRAFT];
  double distances[MAX_AIRCRAFT];
  int count = 0;
  int selectedIndex = -1;
  bool selectedFresh = false;
  double selectedDistance = 0.0;
  const int range = currentRangeKm();
  for (int i = 0; i < aircraftCount; ++i) {
    const Aircraft& a = aircraft[i];
    if (!aircraftFresh(a)) continue;
    if (aircraftIsSelected(a)) selectedFresh = true;
    double lat, lon;
    predictedPosition(a.lat, a.lon, a.speedMps, a.track, a.positionAt, lat, lon);
    double dist = distanceKm(cfgCenterLat, cfgCenterLon, lat, lon);
    if (dist > range || aircraftHiddenByGroundFilter(a)) continue;
    indexes[count] = i;
    distances[count] = dist;
    if (aircraftIsSelected(a)) {
      selectedIndex = i;
      selectedDistance = dist;
    }
    ++count;
  }
  doc["total"] = count;
  doc["selectedOutOfRange"] = selectedFresh && selectedIndex < 0;
  // Важно: API списка не выполняет внешние HTTP-запросы. Маршрут загружается браузером отдельно.
  // Сортировка ближайших бортов по расстоянию от центра радара.
  for (int i = 0; i < count; ++i) {
    for (int j = i + 1; j < count; ++j) {
      if (distances[j] < distances[i]) {
        double td = distances[i]; distances[i] = distances[j]; distances[j] = td;
        int ti = indexes[i]; indexes[i] = indexes[j]; indexes[j] = ti;
      }
    }
  }
  const int outputCount = count < 40 ? count : 40;
  bool selectedIncluded = false;
  for (int j = 0; j < outputCount; ++j) {
    const Aircraft& a = aircraft[indexes[j]];
    addAircraftApiRow(list, a, distances[j]);
    if (selectedIndex >= 0 && indexes[j] == selectedIndex) selectedIncluded = true;
  }
  // Если выбранный борт есть в текущем радиусе, показываем его дополнительно,
  // даже когда он не попал в первые 40 ближайших. Так выбор не выглядит устаревшим.
  if (selectedIndex >= 0 && !selectedIncluded)
    addAircraftApiRow(list, aircraft[selectedIndex], selectedDistance);
  String output;
  serializeJson(doc, output);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", output);
}

void handleAircraftSelect() {
  String icao = server.arg("icao");
  icao.trim();
  icao.toLowerCase();
  if (icao.length() != 0 && !selectionIdValid(icao)) {
    server.send(400, "text/plain; charset=utf-8", tr("Некорректный идентификатор. Настройка не изменена.", "Invalid identifier. Selection was not changed."));
    return;
  }
  preferences.begin("deskradar", false);
  preferences.putString("selicao", icao);
  cfgTrackSelected = server.hasArg("trksel") && icao.length() > 0;
  preferences.putInt("trksel", cfgTrackSelected ? 1 : 0);
  preferences.end();
  cfgSelectedAircraftIcao = icao;
  if (!clockMode) drawRadarScreen(true);
  server.sendHeader("Location", "/aircraft?saved=1");
  server.send(303, "text/plain; charset=utf-8", "");
}

// ---------- Информация о памяти, сборке и состоянии устройства ----------
const char* compiledPartitionSchemeName() {
#if defined(ARDUINO_PARTITION_huge_app)
  return "Huge APP (3MB No OTA/1MB SPIFFS)";
#elif defined(ARDUINO_PARTITION_no_ota)
  return "no_ota (about 2 MB app partition)";
#elif defined(ARDUINO_PARTITION_min_spiffs)
  return "Minimal SPIFFS (1.9MB APP with OTA)";
#else
  return "Схема не определена макросом сборки";
#endif
}

String resetReasonText(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return tr("Включение питания", "Power-on");
    case ESP_RST_EXT: return tr("Внешний сброс", "External reset");
    case ESP_RST_SW: return tr("Программный перезапуск", "Software reset");
    case ESP_RST_PANIC: return tr("Авария/исключение CPU", "CPU panic/exception");
    case ESP_RST_INT_WDT: return tr("Внутренний watchdog", "Interrupt watchdog");
    case ESP_RST_TASK_WDT: return tr("Watchdog задачи", "Task watchdog");
    case ESP_RST_WDT: return tr("Сброс watchdog", "Watchdog reset");
    case ESP_RST_DEEPSLEEP: return tr("Выход из deep sleep", "Deep-sleep wake");
    case ESP_RST_BROWNOUT: return tr("Пониженное напряжение питания", "Brownout");
    case ESP_RST_SDIO: return tr("Сброс через SDIO", "SDIO reset");
    case ESP_RST_USB: return tr("Сброс через USB", "USB reset");
    case ESP_RST_JTAG: return tr("Сброс через JTAG", "JTAG reset");
    case ESP_RST_EFUSE: return tr("Ошибка eFuse", "eFuse error");
    case ESP_RST_PWR_GLITCH: return tr("Сбой питания", "Power glitch");
    case ESP_RST_CPU_LOCKUP: return tr("Блокировка CPU", "CPU lockup");
    default: return tr("Другая причина сброса", "Other reset reason");
  }
}

void addDeviceInfoJson(JsonDocument& doc) {
  doc["firmware"] = FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION;
  doc["chipModel"] = ESP.getChipModel();
  doc["chipRevision"] = ESP.getChipRevision();
  doc["cpuMHz"] = ESP.getCpuFreqMHz();
  doc["sdkVersion"] = ESP.getSdkVersion();
  doc["coreVersion"] = ESP.getCoreVersion();
  doc["buildDateTime"] = String(__DATE__) + " " + String(__TIME__);
  doc["mac"] = hardwareStaMacString();
  doc["flashSize"] = ESP.getFlashChipSize();
  doc["flashSpeed"] = ESP.getFlashChipSpeed();
  doc["flashMode"] = (int)ESP.getFlashChipMode();
  doc["sketchSize"] = ESP.getSketchSize();
  doc["freeSketchSpace"] = ESP.getFreeSketchSpace();
  doc["partitionScheme"] = compiledPartitionSchemeName();
  doc["heapSize"] = ESP.getHeapSize();
  doc["freeHeap"] = ESP.getFreeHeap();
  doc["minFreeHeap"] = ESP.getMinFreeHeap();
  doc["maxAllocHeap"] = ESP.getMaxAllocHeap();
  doc["uptimeSec"] = millis() / 1000UL;
  doc["resetReason"] = resetReasonText(esp_reset_reason());
  doc["displayMode"] = clockMode ? tr("Часы", "Clock") : tr("Радар", "Radar");
  if (WiFi.status() == WL_CONNECTED) {
    doc["network"] = tr("Домашний Wi-Fi", "Home Wi-Fi");
    doc["ip"] = WiFi.localIP().toString();
    doc["rssi"] = WiFi.RSSI();
    doc["wifiConnected"] = true;
  } else if (apMode) {
    doc["network"] = tr("Точка доступа RADAR", "RADAR access point");
    doc["ip"] = WiFi.softAPIP().toString();
    doc["rssi"] = nullptr;
    doc["wifiConnected"] = false;
  } else {
    doc["network"] = tr("Нет подключения к Wi-Fi", "Wi-Fi disconnected");
    doc["ip"] = "—";
    doc["rssi"] = nullptr;
    doc["wifiConnected"] = false;
  }
}

void handleDeviceInfoApi() {
  JsonDocument doc;
  addDeviceInfoJson(doc);
  String output;
  serializeJson(doc, output);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", output);
}

// Поиск сетей Wi-Fi для страницы настроек: без повторов, сильнейшие сверху, до 20 штук.
// Точка доступа RADAR продолжает работать: режим AP_STA включён при запуске.
void handleWifiScanApi() {
  JsonDocument doc;
  JsonArray list = doc["networks"].to<JsonArray>();
  const int found = WiFi.scanNetworks();
  if (found < 0) {
    doc["error"] = true;
  } else {
    const int count = found > 64 ? 64 : found;
    int order[64];
    for (int i = 0; i < count; i++) order[i] = i;
    for (int i = 1; i < count; i++) {          // сортировка по уровню сигнала
      const int v = order[i];
      const int rssiV = WiFi.RSSI(v);
      int j = i - 1;
      while (j >= 0 && WiFi.RSSI(order[j]) < rssiV) {
        order[j + 1] = order[j];
        j--;
      }
      order[j + 1] = v;
    }
    int added = 0;
    for (int k = 0; k < count && added < 20; k++) {
      const int i = order[k];
      const String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;        // скрытая сеть без имени
      bool duplicate = false;
      for (JsonObject item : list) {
        if (item["ssid"].as<String>() == ssid) { duplicate = true; break; }
      }
      if (duplicate) continue;                 // в списке остаётся самый сильный сигнал
      JsonObject item = list.add<JsonObject>();
      item["ssid"] = ssid;
      item["rssi"] = WiFi.RSSI(i);
      item["secure"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
      added++;
    }
  }
  WiFi.scanDelete();
  String output;
  serializeJson(doc, output);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", output);
}

void printDeviceMemoryInfo() {
  Serial.println("--- Сборка и память / Build & memory ---");
  Serial.printf("Прошивка: %s\n", FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION);
  Serial.printf("Чип: %s rev.%d, CPU: %u MHz\n", ESP.getChipModel(), ESP.getChipRevision(), ESP.getCpuFreqMHz());
  Serial.printf("Arduino-ESP32 core: %s; ESP-IDF: %s\n", ESP.getCoreVersion(), ESP.getSdkVersion());
  Serial.printf("Время сборки: %s %s\n", __DATE__, __TIME__);
  Serial.printf("MAC: %s\n", WiFi.macAddress().c_str());
  const char* flashMode = "unknown";
  switch (ESP.getFlashChipMode()) {
    case FM_QIO: flashMode = "QIO"; break; case FM_QOUT: flashMode = "QOUT"; break;
    case FM_DIO: flashMode = "DIO"; break; case FM_DOUT: flashMode = "DOUT"; break;
    case FM_FAST_READ: flashMode = "FAST_READ"; break; case FM_SLOW_READ: flashMode = "SLOW_READ"; break;
    default: break;
  }
  Serial.printf("Flash: %u bytes; speed: %u Hz; mode: %s\n", (unsigned)ESP.getFlashChipSize(), (unsigned)ESP.getFlashChipSpeed(), flashMode);
  Serial.printf("Схема разделов: %s\n", compiledPartitionSchemeName());
  Serial.printf("Размер приложения: %u bytes; свободно в app-разделе: %u bytes\n", (unsigned)ESP.getSketchSize(), (unsigned)ESP.getFreeSketchSpace());
  Serial.printf("Heap: всего %u; свободно %u; минимум свободного %u; крупнейший блок %u bytes\n",
    (unsigned)ESP.getHeapSize(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  Serial.println("Рекомендуется: ESP32C3 Dev Module, Flash 4MB, Huge APP (3MB No OTA/1MB SPIFFS), CPU 160MHz, Flash 80MHz/DIO.");
  Serial.println("-----------------------------------------");
}

String makeSystemPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
    "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>" + tr("Конфигурация устройства", "Device configuration") + "</title>";
  h += R"CSS(<style>:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;margin:4px 0 8px}.card{background:#10251e;border:1px solid #285541;border-radius:16px;padding:16px;margin:14px 0}p{color:#b4d6c8;line-height:1.45}.small{font-size:13px;color:#9dbdaf}.btn,button{display:block;width:100%;text-align:center;padding:13px;border:0;border-radius:10px;background:#285541;color:#fff;text-decoration:none;margin-top:12px;font-weight:700;font-size:16px;cursor:pointer}input[type=file]{display:block;width:100%;margin:14px 0;padding:10px;border:1px solid #477b63;border-radius:9px;background:#06150f;color:white}.danger{background:#8e2525!important;color:#fff!important}.warning{color:#ffd18b!important}.info-table{width:100%;border-collapse:collapse;font-size:14px}.info-table th,.info-table td{padding:8px 5px;border-bottom:1px solid #285541;text-align:left;vertical-align:top;overflow-wrap:anywhere}.info-table th{font-weight:500;color:#b4d6c8;width:53%}.info-table td{color:#e5fff5}.hint{border-left:3px solid #65ffb4;padding-left:10px}</style></head><body><main>)CSS";
  h += "<a class=\"btn\" href=\"/\">" + tr("← Назад к радару", "← Back to radar") + "</a><h1>" + tr("Конфигурация устройства", "Device configuration") + "</h1>";
  h += "<p class=\"small\">" + tr("Прошивка ", "Firmware ") + String(FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION) + "</p>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Сеть и IP-адрес", "Network and IP address") + "</h2><p>" + tr("Ручная настройка статического IP, шлюза, маски и DNS. Этот пункт перенесён сюда, чтобы главная страница радара была компактнее.", "Configure static IP, gateway, subnet mask and DNS. This setting is here to keep the radar home page compact.") + "</p><a class=\"btn\" href=\"/network\">" + tr("Настройки сети вручную →", "Manual network settings →") + "</a></div>";
  h += "<div class=\"card\"><h2>" + tr("Сохранить конфигурацию", "Save configuration") + "</h2><p>" + tr("Обычная копия не содержит пароли и API-ключи. Для полного переноса включите секретные данные и задайте пароль.", "A standard backup excludes passwords and API keys. For a complete transfer, include secrets and set a password.") + "</p><form method=\"post\" action=\"/config/export\"><label style=\"display:block;margin:12px 0\"><input type=\"checkbox\" id=\"includeSecrets\" name=\"include_secrets\" value=\"1\" onchange=\"document.getElementById('backupPassword').required=this.checked;document.getElementById('backupPassword').disabled=!this.checked\"> " + tr("Включить секретные данные (Wi-Fi, OpenSky, FR24, FlyItalyADSB, Stadia Maps, погода)", "Include secrets (Wi-Fi, OpenSky, FR24, FlyItalyADSB, Stadia Maps, weather)") + "</label><input id=\"backupPassword\" name=\"backup_password\" type=\"password\" minlength=\"8\" autocomplete=\"new-password\" disabled placeholder=\"" + tr("Пароль для шифрования (не менее 8 символов)", "Encryption password (at least 8 characters)") + "\" style=\"width:100%;padding:12px;border-radius:9px;background:#06150f;color:white;border:1px solid #477b63\"><button type=\"submit\">" + tr("Скачать резервную копию", "Download backup") + "</button></form><p class=\"small\">" + tr("Полная копия защищена AES-256-GCM. Пароль не сохраняется в устройстве; для восстановления потребуется тот же пароль.", "Full backup is protected with AES-256-GCM. The password is not stored on the device; the same password is required to restore.") + "</p></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Загрузить конфигурацию", "Load configuration") + "</h2><p>" + tr("Выберите резервную копию. Для зашифрованной полной копии укажите пароль; для обычного JSON поле оставьте пустым.", "Choose a backup file. Enter the password for an encrypted full backup; leave it empty for a standard JSON file.") + "</p><form method=\"post\" id=\"configImportForm\" action=\"/config/import\" enctype=\"multipart/form-data\"><input type=\"file\" name=\"configfile\" accept=\".json,application/json\" required><input type=\"password\" name=\"restore_password\" minlength=\"8\" autocomplete=\"current-password\" placeholder=\"" + tr("Пароль полной резервной копии (если файл зашифрован)", "Full backup password (if file is encrypted)") + "\" style=\"width:100%;padding:12px;border-radius:9px;background:#06150f;color:white;border:1px solid #477b63;margin:10px 0\"><button type=\"submit\">" + tr("Загрузить и применить", "Load and apply") + "</button></form></div>";
  h += "<div class=\"card\"><h2>" + tr("Сброс настроек", "Reset settings") + "</h2><p>" + tr("Удаляет всё сохранённое в приборе: настройки, Wi-Fi и ключи API. После перезапуска прибор запускается как новый и открывает точку доступа RADAR, если домашний Wi-Fi не задан.", "Deletes everything saved on the device: settings, Wi-Fi and API keys. After reboot the device starts like new and opens the RADAR access point if no home Wi-Fi is set.") + "</p><form method=\"post\" action=\"/config/reset\" onsubmit=\"return confirm('" + tr("ВНИМАНИЕ! Все сохранённые настройки будут удалены. Продолжить?", "WARNING! All saved settings will be deleted. Continue?") + "')\"><button class=\"danger\" type=\"submit\">" + tr("Сбросить все настройки…", "Reset all settings…") + "</button></form></div>";
  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Информация о памяти и устройстве", "Memory and device information") + "</h2><p class=\"small\">" + tr("Данные обновляются автоматически каждые 15 секунд. Свободное место приложения зависит от выбранной схемы разделов в Arduino IDE.", "Data refreshes every 15 seconds. Free app space depends on the partition scheme selected in Arduino IDE.") + "</p><div id=\"deviceInfoState\" class=\"small\">" + tr("Получение данных…", "Reading device information…") + "</div><table class=\"info-table\"><tbody id=\"deviceInfoRows\"></tbody></table></div>";
  h += R"JS(<script>
const infoBody=document.getElementById('deviceInfoRows');const infoState=document.getElementById('deviceInfoState');
const importForm=document.getElementById('configImportForm');
if(importForm){importForm.addEventListener('submit',async e=>{e.preventDefault();if(!confirm(tx('Применить настройки из файла и перезапустить устройство?','Apply settings from the file and reboot?')))return;const fd=new FormData(importForm);const pass=String(fd.get('restore_password')||'');try{const r=await fetch('/config/import',{method:'POST',body:fd,headers:{'X-Backup-Password':pass}});const html=await r.text();document.open();document.write(html);document.close();}catch(err){alert(tx('Не удалось отправить файл. Проверьте соединение с устройством.','Upload failed. Check the connection to the device.'));}});}
function tx(ru,en){return document.documentElement.lang==='en'?en:ru;}
function bytes(v){if(v===null||v===undefined||!Number.isFinite(Number(v)))return '—';const n=Number(v);if(n>=1048576)return (n/1048576).toFixed(2)+' MiB ('+Math.round(n).toLocaleString()+' B)';if(n>=1024)return (n/1024).toFixed(1)+' KiB ('+Math.round(n).toLocaleString()+' B)';return Math.round(n)+' B';}
function duration(v){let n=Math.max(0,Number(v)||0);const d=Math.floor(n/86400);n%=86400;const h=Math.floor(n/3600);n%=3600;const m=Math.floor(n/60);const s=Math.floor(n%60);return (d?d+'d ':'')+(h? h+'h ':'')+(m?m+'m ':'')+s+'s';}
async function loadDeviceInfo(){try{const r=await fetch('/api/device/info',{cache:'no-store'});if(!r.ok)throw new Error('HTTP '+r.status);const d=await r.json();const rows=[
[tx('Версия прошивки','Firmware version'),d.firmware],
[tx('Микроконтроллер','Microcontroller'),String(d.chipModel)+' rev.'+d.chipRevision],
[tx('Частота CPU','CPU frequency'),d.cpuMHz+' MHz'],
[tx('Версия Arduino-ESP32','Arduino-ESP32 core'),d.coreVersion],
[tx('Версия ESP-IDF','ESP-IDF version'),d.sdkVersion],
[tx('Время сборки','Build timestamp'),d.buildDateTime],
[tx('MAC-адрес','MAC address'),d.mac],
[tx('Схема разделов сборки','Build partition scheme'),d.partitionScheme],
[tx('Flash всего','Total Flash'),bytes(d.flashSize)],
[tx('Частота Flash','Flash frequency'),Math.round(Number(d.flashSpeed)/1000000)+' MHz'],
[tx('Режим Flash','Flash mode'),({0:'QIO',1:'QOUT',2:'DIO',3:'DOUT',4:'FAST_READ',5:'SLOW_READ'})[Number(d.flashMode)]||'Unknown'],
[tx('Размер прошивки','Firmware size'),bytes(d.sketchSize)],
[tx('Свободно в app-разделе','Free app partition'),bytes(d.freeSketchSpace)],
[tx('Heap всего','Total heap'),bytes(d.heapSize)],
[tx('Heap свободно сейчас','Heap free now'),bytes(d.freeHeap)],
[tx('Минимум свободного heap','Minimum free heap'),bytes(d.minFreeHeap)],
[tx('Крупнейший блок heap','Largest heap block'),bytes(d.maxAllocHeap)],
[tx('Время работы','Uptime'),duration(d.uptimeSec)],
[tx('Причина последнего сброса','Last reset reason'),d.resetReason],
[tx('Режим дисплея','Display mode'),d.displayMode],
[tx('Сеть','Network'),d.network+' — '+d.ip+(d.wifiConnected?' (RSSI '+d.rssi+' dBm)':'')]
];infoBody.replaceChildren();for(const pair of rows){const row=document.createElement('tr');const th=document.createElement('th');const td=document.createElement('td');th.textContent=String(pair[0]);td.textContent=pair[1]===null||pair[1]===undefined?'—':String(pair[1]);row.append(th,td);infoBody.append(row);}infoState.textContent=tx('Обновлено: ','Updated: ')+new Date().toLocaleTimeString();}catch(e){infoState.textContent=tx('Не удалось прочитать сведения об устройстве.','Could not read device information.');}}
loadDeviceInfo();setInterval(()=>{if(document.visibilityState==='visible')loadDeviceInfo();},15000);
</script>)JS";
  h += "</main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

void handleSystemPage() { sendPageStreamed([]() { makeSystemPage(true); }); }

static constexpr uint32_t CONFIG_BACKUP_PBKDF2_ITERATIONS = 120000;
static constexpr size_t CONFIG_BACKUP_SALT_LEN = 16;
static constexpr size_t CONFIG_BACKUP_IV_LEN = 12;
static constexpr size_t CONFIG_BACKUP_TAG_LEN = 16;

bool deriveConfigBackupKey(const String& password, const uint8_t* salt, uint8_t key[32]) {
  // ESP32 Arduino Core 3.x / mbedTLS 3.x exposes the one-shot PBKDF2 API.
  // Keep the KDF parameters identical so backups remain interoperable.
  const int rc = mbedtls_pkcs5_pbkdf2_hmac_ext(
    MBEDTLS_MD_SHA256,
    reinterpret_cast<const unsigned char*>(password.c_str()), password.length(),
    salt, CONFIG_BACKUP_SALT_LEN, CONFIG_BACKUP_PBKDF2_ITERATIONS, 32, key);
  return rc == 0;
}

bool base64EncodeConfig(const uint8_t* input, size_t inputLen, String& output) {
  size_t needed = 0;
  int rc = mbedtls_base64_encode(nullptr, 0, &needed, input, inputLen);
  if (rc != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL && rc != 0) return false;
  char* buffer = (char*)malloc(needed + 1);
  if (!buffer) return false;
  rc = mbedtls_base64_encode((unsigned char*)buffer, needed, &needed, input, inputLen);
  if (rc == 0) { buffer[needed] = 0; output = buffer; }
  memset(buffer, 0, needed + 1); free(buffer);
  return rc == 0;
}

bool base64DecodeConfig(const char* input, uint8_t** output, size_t* outputLen) {
  if (!input || !output || !outputLen) return false;
  const size_t inputLen = strlen(input);
  size_t needed = 0;
  int rc = mbedtls_base64_decode(nullptr, 0, &needed, (const unsigned char*)input, inputLen);
  if (rc != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL && rc != 0) return false;
  uint8_t* buffer = (uint8_t*)malloc(needed ? needed : 1);
  if (!buffer) return false;
  rc = mbedtls_base64_decode(buffer, needed, &needed, (const unsigned char*)input, inputLen);
  if (rc != 0) { memset(buffer, 0, needed); free(buffer); return false; }
  *output = buffer; *outputLen = needed; return true;
}

bool encryptConfigBackup(const String& plain, const String& password, String& output) {
  if (password.length() < 8 || plain.length() == 0 || plain.length() > CONFIG_UPLOAD_MAX) return false;
  uint8_t salt[CONFIG_BACKUP_SALT_LEN], iv[CONFIG_BACKUP_IV_LEN], key[32], tag[CONFIG_BACKUP_TAG_LEN];
  esp_fill_random(salt, sizeof(salt)); esp_fill_random(iv, sizeof(iv));
  if (!deriveConfigBackupKey(password, salt, key)) return false;
  uint8_t* cipher = (uint8_t*)malloc(plain.length());
  if (!cipher) { memset(key, 0, sizeof(key)); return false; }
  mbedtls_gcm_context gcm; mbedtls_gcm_init(&gcm);
  int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
  if (rc == 0) rc = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, plain.length(), iv, sizeof(iv),
    nullptr, 0, (const unsigned char*)plain.c_str(), cipher, sizeof(tag), tag);
  mbedtls_gcm_free(&gcm); memset(key, 0, sizeof(key));
  if (rc != 0) { memset(cipher, 0, plain.length()); free(cipher); return false; }
  String salt64, iv64, tag64, data64;
  bool encoded = base64EncodeConfig(salt, sizeof(salt), salt64) && base64EncodeConfig(iv, sizeof(iv), iv64) &&
    base64EncodeConfig(tag, sizeof(tag), tag64) && base64EncodeConfig(cipher, plain.length(), data64);
  memset(cipher, 0, plain.length()); free(cipher);
  if (!encoded) return false;
  JsonDocument envelope;
  envelope["format"] = "Flight Radar-D & Clock encrypted configuration";
  envelope["schema"] = 1;
  envelope["algorithm"] = "PBKDF2-HMAC-SHA256/AES-256-GCM";
  envelope["iterations"] = CONFIG_BACKUP_PBKDF2_ITERATIONS;
  envelope["salt"] = salt64; envelope["iv"] = iv64; envelope["tag"] = tag64; envelope["data"] = data64;
  output = ""; serializeJson(envelope, output);
  memset(salt, 0, sizeof(salt)); memset(iv, 0, sizeof(iv)); memset(tag, 0, sizeof(tag));
  return output.length() > 0 && output.length() <= CONFIG_UPLOAD_MAX;
}

bool decryptConfigBackup(JsonDocument& envelope, const String& password, String& plain) {
  if (password.length() < 8 || envelope["format"] != "Flight Radar-D & Clock encrypted configuration" ||
      envelope["schema"].as<int>() != 1 || envelope["algorithm"] != "PBKDF2-HMAC-SHA256/AES-256-GCM" ||
      envelope["iterations"].as<uint32_t>() != CONFIG_BACKUP_PBKDF2_ITERATIONS) return false;
  uint8_t *salt=nullptr, *iv=nullptr, *tag=nullptr, *cipher=nullptr;
  size_t saltLen=0, ivLen=0, tagLen=0, cipherLen=0;
  bool ok = base64DecodeConfig(envelope["salt"].as<const char*>(), &salt, &saltLen) &&
    base64DecodeConfig(envelope["iv"].as<const char*>(), &iv, &ivLen) && base64DecodeConfig(envelope["tag"].as<const char*>(), &tag, &tagLen) &&
    base64DecodeConfig(envelope["data"].as<const char*>(), &cipher, &cipherLen);
  if (!ok || saltLen != CONFIG_BACKUP_SALT_LEN || ivLen != CONFIG_BACKUP_IV_LEN || tagLen != CONFIG_BACKUP_TAG_LEN ||
      cipherLen == 0 || cipherLen > CONFIG_UPLOAD_MAX) { ok=false; goto cleanup; }
  {
    uint8_t key[32]; uint8_t* decoded=(uint8_t*)malloc(cipherLen + 1);
    if (!decoded || !deriveConfigBackupKey(password, salt, key)) { if(decoded) free(decoded); memset(key,0,sizeof(key)); ok=false; goto cleanup; }
    mbedtls_gcm_context gcm; mbedtls_gcm_init(&gcm);
    int rc=mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) rc=mbedtls_gcm_auth_decrypt(&gcm, cipherLen, iv, ivLen, nullptr, 0, tag, tagLen, cipher, decoded);
    mbedtls_gcm_free(&gcm); memset(key,0,sizeof(key));
    if (rc != 0) { memset(decoded,0,cipherLen); free(decoded); ok=false; goto cleanup; }
    decoded[cipherLen]=0; plain=String((const char*)decoded); memset(decoded,0,cipherLen); free(decoded);
  }
cleanup:
  if(salt){memset(salt,0,saltLen);free(salt);} if(iv){memset(iv,0,ivLen);free(iv);}
  if(tag){memset(tag,0,tagLen);free(tag);} if(cipher){memset(cipher,0,cipherLen);free(cipher);}
  return ok;
}

void handleConfigExport() {
  const bool fullBackup = server.arg("include_secrets") == "1";
  String password = server.arg("backup_password");
  if (fullBackup && password.length() < 8) {
    server.send(400, "text/plain; charset=utf-8", tr("Для полной копии задайте пароль не короче 8 символов.", "For a full backup, set a password of at least 8 characters.")); return;
  }
  JsonDocument doc;
  doc["format"] = "Flight Radar-D & Clock configuration";
  doc["schema"] = fullBackup ? 2 : 1;
  doc["firmware"] = FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION;
  JsonArray entries = doc["entries"].to<JsonArray>();
  preferences.begin("deskradar", true);
  for (size_t i = 0; i < CONFIG_BACKUP_KEY_COUNT; ++i) {
    const char* key = CONFIG_BACKUP_KEYS[i].key;
    if (isSecretConfigKey(key)) continue;
    if (preferences.isKey(key)) addBackupEntry(entries, key, CONFIG_BACKUP_KEYS[i].type);
    else {
      if (strcmp(key, "ssid") == 0) addBackupStringValue(entries, key, cfgWifiSsid);
      else if (strcmp(key, "st_ip_on") == 0) addBackupBoolValue(entries, key, cfgStaticIpEnabled);
      else if (strcmp(key, "st_ip") == 0) addBackupStringValue(entries, key, cfgStaticIp);
      else if (strcmp(key, "st_gw") == 0) addBackupStringValue(entries, key, cfgGateway);
      else if (strcmp(key, "st_mask") == 0) addBackupStringValue(entries, key, cfgSubnet);
      else if (strcmp(key, "st_dns1") == 0) addBackupStringValue(entries, key, cfgDns1);
      else if (strcmp(key, "st_dns2") == 0) addBackupStringValue(entries, key, cfgDns2);
      else if (strcmp(key, "selicao") == 0) addBackupStringValue(entries, key, cfgSelectedAircraftIcao);
      else if (strcmp(key, "trailon") == 0) addBackupIntValue(entries, key, cfgTrailsEnabled ? 1 : 0);
      else if (strcmp(key, "trailsec") == 0) addBackupIntValue(entries, key, cfgTrailDurationSec);
      else if (strcmp(key, "mapon") == 0) addBackupIntValue(entries, key, cfgMapEnabled ? 1 : 0);
      else if (strcmp(key, "apton") == 0) addBackupIntValue(entries, key, cfgAirportsEnabled ? 1 : 0);
      else if (strcmp(key, "flyon") == 0) addBackupIntValue(entries, key, cfgFlyItalyEnabled ? 1 : 0);
      else if (strcmp(key, "showtype") == 0) addBackupBoolValue(entries, key, cfgShowAircraftType);
      else if (strcmp(key, "showfl") == 0) addBackupBoolValue(entries, key, cfgShowFlightNumber);
       else if (strcmp(key, "showreg") == 0) addBackupBoolValue(entries, key, cfgShowRegistration);
       else if (strcmp(key, "showgndlbl") == 0) addBackupBoolValue(entries, key, cfgShowGroundLabel);
       else if (strcmp(key, "showagelbl") == 0) addBackupBoolValue(entries, key, cfgShowAgeLabel);
      else if (strcmp(key, "hidegnd") == 0) addBackupBoolValue(entries, key, cfgHideGroundAircraft);
      else if (strcmp(key, "hidespd") == 0) addBackupIntValue(entries, key, cfgHideSpeedBelowKmh);
      else if (strcmp(key, "maxlbl") == 0) addBackupIntValue(entries, key, cfgMaxLabels);
      else if (strcmp(key, "mdnssfx") == 0) addBackupStringValue(entries, key, "");
      else if (strcmp(key, "lblver") == 0) addBackupIntValue(entries, key, 2);
      else if (strcmp(key, "nightoff") == 0) addBackupIntValue(entries, key, 0);
      else if (strcmp(key, "rndpaused") == 0) addBackupIntValue(entries, key, randomPaused ? 1 : 0);
    }
  }
  if (fullBackup) {
    addBackupStringValue(entries, "wpass", preferences.getString("wpass", cfgWifiPassword));
    addBackupStringValue(entries, "osid", preferences.getString("osid", cfgOpenSkyClientId));
    addBackupStringValue(entries, "ossec", preferences.getString("ossec", cfgOpenSkyClientSecret));
    addBackupStringValue(entries, "fr24tok", preferences.getString("fr24tok", cfgFr24Token));
    addBackupStringValue(entries, "flykey", preferences.getString("flykey", cfgFlyItalyKey));
    addBackupStringValue(entries, "stadiakey", preferences.getString("stadiakey", cfgStadiaKey));
    addBackupStringValue(entries, "wxowm", preferences.getString("wxowm", cfgWxKeyOwm));
    addBackupStringValue(entries, "wxws", preferences.getString("wxws", cfgWxKeyWs));
  }
  preferences.end();
  String plain;
  if (doc.overflowed()) { server.send(500, "text/plain; charset=utf-8", tr("Недостаточно памяти для формирования копии.", "Not enough memory to create backup.")); return; }
  serializeJson(doc, plain);
  if (plain.length() == 0 || plain.length() > CONFIG_UPLOAD_MAX) { server.send(500, "text/plain; charset=utf-8", tr("Размер резервной копии превышает допустимый.", "Backup size exceeds the supported limit.")); return; }
  String output;
  if (fullBackup) {
    const bool encrypted = encryptConfigBackup(plain, password, output);
    password = "";
    if (!encrypted) { plain = "";
      server.send(500, "text/plain; charset=utf-8", tr("Не удалось зашифровать резервную копию (недостаточно памяти или ошибка криптографии).", "Could not encrypt backup (out of memory or cryptographic error).")); return;
    }
    server.sendHeader("Content-Disposition", "attachment; filename=Flight_Radar_D_Clock_full_backup.enc.json");
  } else {
    output = plain;
    server.sendHeader("Content-Disposition", "attachment; filename=Flight_Radar_D_Clock_config.json");
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", output);
  if (fullBackup) { plain = ""; output = ""; }
}

void handleConfigUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    configUploadSize = 0;
    configUploadTooLarge = !ensureConfigUploadBuffer();   // нет памяти: импорт вернёт ошибку
    configUploadStarted = true;
    configUploadFinished = false;
    if (configUploadBuffer) configUploadBuffer[0] = '\0';
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (configUploadSize + upload.currentSize > CONFIG_UPLOAD_MAX) {
      configUploadTooLarge = true;
    } else if (!configUploadTooLarge) {
      memcpy(configUploadBuffer + configUploadSize, upload.buf, upload.currentSize);
      configUploadSize += upload.currentSize;
      configUploadBuffer[configUploadSize] = '\0';
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    configUploadFinished = true;
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    configUploadTooLarge = true;
  }
}

void resetUploadBufferState() {
  if (configUploadBuffer) {
    if (configUploadSize > 0) memset(configUploadBuffer, 0, configUploadSize);
    free(configUploadBuffer);
    configUploadBuffer = nullptr;
  }
  configUploadSize = 0;
  configUploadTooLarge = false;
  configUploadStarted = false;
  configUploadFinished = false;
}

void sendOpenSkyImportError(int statusCode, const String& reason) {
  String h = "<!doctype html><html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><body style=\"font:17px system-ui;background:#07120f;color:#e5fff5;padding:22px\"><h2>" + tr("Не удалось загрузить OpenSky JSON", "OpenSky JSON upload failed") + "</h2><p>" + reason + "</p><p><a style=\"color:#83dfff\" href=\"/opensky-import\">" + tr("Вернуться и выбрать другой файл", "Return and select another file") + "</a></p></body></html>";
  server.send(statusCode, "text/html; charset=utf-8", h);
}

void handleOpenSkyCredentialsDone() {
  const bool wasTooLarge = configUploadTooLarge;
  const bool hadCompleteUpload = configUploadStarted && configUploadFinished;
  const size_t uploadedSize = configUploadSize;
  if (wasTooLarge || !hadCompleteUpload || uploadedSize == 0) {
    resetUploadBufferState();
    sendOpenSkyImportError(413, tr("Файл пуст или превышает 16 КБ. Настройки не изменены.", "File is empty or larger than 16 KB. Settings were not changed."));
    return;
  }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, configUploadBuffer, uploadedSize);
  if (err || !doc.is<JsonObject>()) {
    resetUploadBufferState();
    sendOpenSkyImportError(400, tr("Файл не является корректным JSON-объектом.", "The file is not a valid JSON object."));
    return;
  }
  const char* idRaw = doc["clientId"].is<const char*>() ? doc["clientId"].as<const char*>() : nullptr;
  if (!idRaw && doc["client_id"].is<const char*>()) idRaw = doc["client_id"].as<const char*>();
  const char* secretRaw = doc["clientSecret"].is<const char*>() ? doc["clientSecret"].as<const char*>() : nullptr;
  if (!secretRaw && doc["client_secret"].is<const char*>()) secretRaw = doc["client_secret"].as<const char*>();
  String importedId = idRaw ? String(idRaw) : String();
  String importedSecret = secretRaw ? String(secretRaw) : String();
  importedId.trim();
  importedSecret.trim();
  if (importedId.length() == 0 || importedSecret.length() == 0 || importedId.length() > 256 || importedSecret.length() > 512) {
    resetUploadBufferState();
    sendOpenSkyImportError(400, tr("В JSON должны быть непустые строки clientId и clientSecret (или client_id и client_secret); превышение допустимой длины не принимается.", "JSON must contain non-empty clientId and clientSecret strings (or client_id and client_secret); overlong values are rejected."));
    return;
  }
  // Save only the two OpenSky credentials. Never echo or log their values.
  preferences.begin("deskradar", false);
  preferences.putString("osid", importedId);
  preferences.putString("ossec", importedSecret);
  preferences.end();
  cfgOpenSkyClientId = importedId;
  cfgOpenSkyClientSecret = importedSecret;
  applySourcesChanged(true);
  resetUploadBufferState();
  server.sendHeader("Location", "/opensky-import?saved=1");
  server.send(303, "text/plain; charset=utf-8", "");
}

char backupTypeForKey(const char* key) {
  if (isSecretConfigKey(key)) return 's';
  for (size_t i = 0; i < CONFIG_BACKUP_KEY_COUNT; ++i) {
    if (strcmp(CONFIG_BACKUP_KEYS[i].key, key) == 0) return CONFIG_BACKUP_KEYS[i].type;
  }
  return 0;
}

String rebootMessagePage(const String& title, const String& message) {
  String h = "<!doctype html><html><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><body style=\"font:18px system-ui;background:#07120f;color:#e5fff5;padding:24px\"><h2>" + title + "</h2><p>" + message + "</p><p>" + tr("Устройство перезапускается. Если IP-адрес изменился, проверьте его на дисплее или подключитесь к сети RADAR и откройте http://192.168.4.1.", "The device is rebooting. If its IP address changes, check the display or connect to the RADAR network and open http://192.168.4.1.") + "</p></body></html>";
  return h;
}

void handleConfigImportDone() {
  const bool wasTooLarge = configUploadTooLarge;
  const bool hadCompleteUpload = configUploadStarted && configUploadFinished;
  const size_t uploadedSize = configUploadSize;
  configUploadTooLarge = false; configUploadStarted = false; configUploadFinished = false;
  if (wasTooLarge || !hadCompleteUpload || uploadedSize == 0) {
    resetUploadBufferState();
    server.send(413, "text/plain; charset=utf-8", tr("Файл пуст или слишком большой (максимум 16 КБ). Настройки не изменены.", "File is empty or too large (maximum 16 KB). Settings were not changed.")); return;
  }
  JsonDocument incoming;
  DeserializationError err = deserializeJson(incoming, configUploadBuffer, uploadedSize);
  if (err || !incoming.is<JsonObject>()) {
    resetUploadBufferState(); server.send(400, "text/plain; charset=utf-8", tr("Некорректный JSON. Настройки не изменены.", "Invalid JSON. Settings were not changed.")); return;
  }
  bool fullBackup = false;
  JsonDocument doc;
  if (incoming["format"] == "Flight Radar-D & Clock encrypted configuration") {
    String password = server.header("X-Backup-Password");
    String plain;
    if (password.length() < 8 || !decryptConfigBackup(incoming, password, plain)) {
      resetUploadBufferState();
      server.send(400, "text/plain; charset=utf-8", tr("Не удалось расшифровать файл: неверный пароль, повреждение или неподдерживаемый формат. Настройки не изменены.", "Could not decrypt file: wrong password, corruption, or unsupported format. Settings were not changed.")); return;
    }
    incoming.clear();
    err = deserializeJson(doc, plain);
    password = ""; plain = "";
    if (err) { resetUploadBufferState(); server.send(400, "text/plain; charset=utf-8", tr("Расшифрованные данные повреждены. Настройки не изменены.", "Decrypted data is corrupted. Settings were not changed.")); return; }
    fullBackup = true;
  } else {
    incoming.clear();
    err = deserializeJson(doc, configUploadBuffer, uploadedSize);
    if (err) { resetUploadBufferState(); server.send(400, "text/plain; charset=utf-8", tr("Некорректный JSON. Настройки не изменены.", "Invalid JSON. Settings were not changed.")); return; }
  }
  const int schema = doc["schema"].as<int>();
  if (doc["format"] != "Flight Radar-D & Clock configuration" ||
      (fullBackup ? schema != 2 : schema != 1) || !doc["entries"].is<JsonArray>()) {
    resetUploadBufferState(); server.send(400, "text/plain; charset=utf-8", tr("Некорректный файл конфигурации. Настройки не изменены.", "Invalid configuration file. Settings were not changed.")); return;
  }
  JsonArray entries = doc["entries"].as<JsonArray>();
  size_t supported = 0; bool foundSecret[8] = {false,false,false,false,false,false,false,false};
  const char* secretNames[8] = {"wpass","osid","ossec","fr24tok","flykey","stadiakey","wxowm","wxws"};
  for (JsonVariant item : entries) {
    if (!item.is<JsonArray>()) { resetUploadBufferState(); server.send(400,"text/plain; charset=utf-8",tr("Некорректная запись. Настройки не изменены.","Invalid entry. Settings were not changed.")); return; }
    JsonArray row=item.as<JsonArray>();
    if(row.size()!=3 || !row[0].is<const char*>() || !row[1].is<const char*>()) { resetUploadBufferState(); server.send(400,"text/plain; charset=utf-8",tr("Некорректная запись. Настройки не изменены.","Invalid entry. Settings were not changed.")); return; }
    const char* key=row[0].as<const char*>(); const char* type=row[1].as<const char*>();
    if(isSecretConfigKey(key) && !fullBackup) continue;
    const char expected=backupTypeForKey(key); if(!expected) continue;
    if(strlen(type)!=1 || type[0]!=expected) { resetUploadBufferState(); server.send(400,"text/plain; charset=utf-8",tr("Тип значения не совпадает с ключом. Настройки не изменены.","Value type mismatch. Settings were not changed.")); return; }
    JsonVariant value=row[2];
    bool typeOk=(expected=='s' && value.is<const char*>()) || (expected=='b' && value.is<bool>()) || (expected=='i' && value.is<int>()) || (expected=='d' && value.is<double>());
    if(!typeOk || (expected=='s' && strlen(value.as<const char*>())>512)) { resetUploadBufferState(); server.send(400,"text/plain; charset=utf-8",tr("Некорректное или слишком длинное значение. Настройки не изменены.","Invalid or overlong value. Settings were not changed.")); return; }
    if(isSecretConfigKey(key)) { for(size_t j=0;j<8;j++) if(strcmp(key,secretNames[j])==0) foundSecret[j]=true; }
    supported++;
  }
  if(supported==0 || (fullBackup && !(foundSecret[0] && foundSecret[1] && foundSecret[2] && foundSecret[3] && foundSecret[4] && foundSecret[5] && foundSecret[6] && foundSecret[7]))) { resetUploadBufferState(); server.send(400,"text/plain; charset=utf-8",tr("В полной копии отсутствуют секретные поля. Настройки не изменены.","The full backup is missing secret fields. Settings were not changed.")); return; }
  // All validation and authenticated decryption are complete. NVS is untouched until this point.
  preferences.begin("deskradar", false);
  String preserved[8];
  if(!fullBackup) {
    preserved[0]=preferences.getString("wpass",cfgWifiPassword); preserved[1]=preferences.getString("osid",cfgOpenSkyClientId);
    preserved[2]=preferences.getString("ossec",cfgOpenSkyClientSecret); preserved[3]=preferences.getString("fr24tok",cfgFr24Token);
    preserved[4]=preferences.getString("flykey",cfgFlyItalyKey); preserved[5]=preferences.getString("stadiakey",cfgStadiaKey);
    preserved[6]=preferences.getString("wxowm",cfgWxKeyOwm); preserved[7]=preferences.getString("wxws",cfgWxKeyWs);
  }
  preferences.clear();
  for(JsonVariant item:entries) {
    JsonArray row=item.as<JsonArray>(); const char* key=row[0].as<const char*>();
    if(isSecretConfigKey(key) && !fullBackup) continue;
    const char type=backupTypeForKey(key); if(!type) continue; JsonVariant value=row[2];
    if(type=='s') preferences.putString(key,value.as<const char*>());
    else if(type=='b') preferences.putBool(key,value.as<bool>());
    else if(type=='d') preferences.putDouble(key,value.as<double>());
    else preferences.putInt(key,value.as<int>());
  }
  if(!fullBackup) for(size_t i=0;i<8;i++) if(preserved[i].length()) preferences.putString(secretNames[i],preserved[i]);
  preferences.end();
  resetUploadBufferState();
  server.send(200,"text/html; charset=utf-8",rebootMessagePage(tr("Конфигурация восстановлена", "Configuration restored"),tr(fullBackup?"Полная конфигурация вместе с секретными данными восстановлена. Выполняется перезапуск.":"Настройки восстановлены; секретные данные текущего устройства сохранены. Выполняется перезапуск.",fullBackup?"Full configuration including secrets restored. Rebooting now.":"Settings restored; this device's secrets were preserved. Rebooting now.")));
  delay(900); ESP.restart();
}

void handleConfigReset() {
  preferences.begin("deskradar", false);
  preferences.clear();
  preferences.end();
  server.send(200, "text/html; charset=utf-8", rebootMessagePage(tr("Сброс настроек", "Settings reset"), tr("Все данные прибора удалены: настройки, Wi-Fi и ключи API. Выполняется перезапуск.", "All device data was deleted: settings, Wi-Fi and API keys. Rebooting now.")));
  delay(900);
  WiFi.disconnect(true, true);   // стереть сохранённые Wi-Fi-данные драйвера
  ESP.restart();
}

// Серийный номер: FR- и последние 3 байта MAC из eFuse чипа (уникальны для каждого экземпляра).
String deviceSerial() {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char buf[12];
  snprintf(buf, sizeof(buf), "FR-%02X%02X%02X", mac[3], mac[4], mac[5]);
  return String(buf);
}

// Суффикс mDNS: 1–8 символов a-z, 0-9, дефис; пусто — только "radar".
String sanitizeMdnsSuffix(const String& raw) {
  String out;
  for (size_t i = 0; i < raw.length() && out.length() < 8; ++i) {
    char c = (char)tolower((unsigned char)raw[i]);
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') out += c;
  }
  while (out.startsWith("-")) out.remove(0, 1);
  while (out.endsWith("-")) out.remove(out.length() - 1);
  return out;
}

String loadMdnsSuffix() {
  preferences.begin("deskradar", true);
  String sfx = preferences.getString("mdnssfx", "");
  preferences.end();
  return sanitizeMdnsSuffix(sfx);
}

String mdnsHostName() {
  String sfx = loadMdnsSuffix();
  return sfx.length() ? String("radar-") + sfx : String("radar");
}

void startWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/network", HTTP_GET, handleNetworkPage);
  server.on("/netsave", HTTP_POST, handleNetworkSave);
  server.on("/lang", HTTP_GET, handleLang);
  server.on("/clock", HTTP_GET, handleClockPage);
  server.on("/clocksave", HTTP_POST, handleClockSave);
  server.on("/clocksync", HTTP_POST, handleClockBrowserSync);
  server.on("/clockntpreset", HTTP_GET, handleClockNtpReset);
  server.on("/mode", HTTP_GET, handleMode);
  server.on("/sources", HTTP_GET, handleSourcesPage);
  server.on("/beta-api", HTTP_GET, handleBetaApiPage);
  server.on("/beta-api-save", HTTP_POST, handleBetaApiSave);
  server.on("/weather", HTTP_GET, handleWeatherPage);
  server.on("/weathersave", HTTP_POST, handleWeatherSave);
  server.on("/instruction", HTTP_GET, handleInstructionPage);
  server.on("/volpert", HTTP_GET, handleVolpertPage);
  server.on("/api-help", HTTP_GET, handleApiHelpPage);
  server.on("/opensky-import", HTTP_GET, handleOpenSkyImportPage);
  server.on("/opensky/import", HTTP_POST, handleOpenSkyCredentialsDone, handleConfigUpload);
  server.on("/api/sources/diag", HTTP_GET, handleSourceDiagnosticsApi);
  server.on("/api/device/info", HTTP_GET, handleDeviceInfoApi);
  server.on("/api/wifi/scan", HTTP_GET, handleWifiScanApi);
  server.on("/aircraft", HTTP_GET, handleAircraftPage);
  server.on("/aircraft/ground-filter", HTTP_POST, handleGroundFilterSave);
  server.on("/stadiasave", HTTP_POST, handleStadiaSave);
  server.on("/api/aircraft", HTTP_GET, handleAircraftApi);
  server.on("/aircraft/select", HTTP_POST, handleAircraftSelect);
  server.on("/scales", HTTP_GET, handleScalesPage);
  server.on("/scalessave", HTTP_POST, handleScalesSave);
  server.on("/sourcessave", HTTP_POST, handleSourcesSave);
  server.on("/system", HTTP_GET, handleSystemPage);
  server.on("/config/export", HTTP_POST, handleConfigExport);
  server.on("/config/import", HTTP_POST, handleConfigImportDone, handleConfigUpload);
  server.on("/config/reset", HTTP_POST, handleConfigReset);
  server.on("/favicon.ico", HTTP_GET, []() { server.send(204, "text/plain", ""); });
  server.onNotFound(handleRoot);
  server.collectHeaders(CONFIG_BACKUP_HEADER_KEYS, 1);
  server.begin();
}

// ---------- Кнопка BOOT: фронты ловятся прерыванием, поэтому нажатия не теряются ----------
// даже когда loop занят запросом к серверу.
volatile uint32_t btnLastEdgeMs = 0;
volatile uint32_t btnPressMs = 0;
volatile bool btnDown = false;
volatile bool btnLongFired = false;
volatile bool btnLongPending = false;  // удержание 3 с зафиксировано прерыванием, переключить режим в loop
volatile uint8_t btnShortPending = 0;   // число непрочитанных коротких нажатий
unsigned long scaleRefetchAt = 0;       // когда после смены масштаба обновить данные
unsigned long scalePersistAt = 0;       // сохраняем масштаб после паузы в нажатиях
bool scalePersistPending = false;

void finishNetworkWaitToClock() {
  bootNetworkSplashActive = false;
  bootNetworkWaitForClock = false;
  clockMode = true; // после неудачного подключения выводим круглые часы, не радар
  releaseRadarBandSprite();
  cfgClockStyle = 3; // без интернета часы открываются авиагоризонтом (только на этот запуск, не сохраняется)
  autoSelectPending = false;
  scaleSelectPending = false;
  __atomic_exchange_n(&btnShortPending, (uint8_t)0, __ATOMIC_SEQ_CST);
  // Если BOOT всё ещё удерживается, помечаем нажатие обработанным, чтобы
  // удержание дольше 3 секунд не переключило часы обратно в радар.
  if (digitalRead(RADAR_BOOT_PIN) == LOW) {
    btnDown = true;
    btnLongFired = true;
    btnPressMs = millis();
  } else {
    btnDown = false;
    btnLongFired = false;
  }
  drawClockStatic();
  updateClock();
}

void IRAM_ATTR btnIsr() {
  uint32_t now = millis();
  if (now - btnLastEdgeMs < 30) return;      // дребезг контактов
  bool down = (digitalRead(RADAR_BOOT_PIN) == LOW);
  if (down == btnDown) return;
  btnLastEdgeMs = now;
  btnDown = down;
  if (down) {
    btnPressMs = now;
    btnLongFired = false;
  } else if (!btnLongFired) {
    // Длительность считаем по времени в прерывании: loop может быть занят запросом к серверу.
    if (now - btnPressMs >= 3000) {
      btnLongPending = true;
      btnLongFired = true;
    } else if (btnShortPending < 8) {
      btnShortPending = btnShortPending + 1;
    }
  }
}

// Есть необработанное нажатие: длинные запросы к серверам прерываются, чтобы кнопка отвечала сразу.
bool buttonEventPending() {
  return btnShortPending > 0 || btnLongPending || (btnDown && !btnLongFired && millis() - btnPressMs >= 3000);
}

// ---------- OAuth ----------
String accessToken;
unsigned long tokenReceivedAt = 0;

// ---------- Самолёты: список на экране и результат текущего цикла ----------
Aircraft aircraft[MAX_AIRCRAFT];
int aircraftCount = 0;
int lastTrafficCount = 0;
Aircraft merged[MAX_AIRCRAFT];
int mergedCount = 0;
int lastOAuthHttpCode = 0;

// История координат каждого борта. Координаты храним географически,
// чтобы след автоматически перестраивался при смене масштаба радара.
constexpr int TRAIL_POINTS_MAX = 13; // до ~120 секунд при выборке раз в 10 секунд
constexpr unsigned long TRAIL_SAMPLE_INTERVAL_MS = 8000UL;
constexpr uint8_t TRAIL_KEEP_EVERY = 3;   // записываем каждую третью выборку (экономия памяти)
struct AircraftTrailPoint { float lat; float lon; uint32_t at; };
struct AircraftTrail {
  char icao[7];
  uint8_t sampleSkip;   // счётчик выборок: записываем каждую TRAIL_KEEP_EVERY-ю
  AircraftTrailPoint points[TRAIL_POINTS_MAX];
  uint8_t count;
  uint32_t lastRecordedAt;
};
AircraftTrail* aircraftTrails = nullptr;   // выделяются при включении следов, освобождаются при выключении

SourceState srcOpenSky = {0, 0, 0};
SourceState srcAdsb = {0, 0, 0};
SourceState srcAirplanes = {0, 0, 0};
SourceState srcAdsbLol = {0, 0, 0};
SourceState srcAdsbOne = {0, 0, 0};
SourceState srcFr24 = {0, 0, 0};
SourceState srcFr24s = {0, 0, 0};
// FR24 Live Feed runs standalone; all other aircraft providers pause while enabled.
SourceState srcFlyItaly = {0, 0, 0};

bool haveSuccessfulData = false;
unsigned long lastFetchOkAt = 0;   // когда последний раз получили данные
unsigned long lastUpdate = 0;
unsigned long lastAnimation = 0;

// Позиция свежая, если ей не больше MAX_POSITION_AGE_S секунд.
bool aircraftFresh(const Aircraft& a) {
  return millis() - a.positionAt <= (unsigned long)(MAX_POSITION_AGE_S * 1000.0);
}
// Скрываем борта со скоростью ровно 0.0 (неизвестная скорость = -1 и не скрывается) и стоящие на земле, если включено.
bool aircraftHiddenByGroundFilter(const Aircraft& a) {
  // Скорость неизвестна (-1) — не скрываем; иначе скрываем борта со скоростью не выше порога (км/ч).
  if (a.speedMps >= 0.0 && a.speedMps * 3.6 <= cfgHideSpeedBelowKmh) return true;
  return cfgHideGroundAircraft && a.onGroundKnown && a.onGround;
}

unsigned long positionAtFromAge(double ageS) {
  unsigned long now = millis();
  unsigned long ageMs = (unsigned long)(ageS * 1000.0);
  return now > ageMs ? now - ageMs : 0;
}

void setIcao(char* dst, const char* src) {
  size_t n = 0;
  for (; src[n] && n < 6; n++) dst[n] = (char)tolower((unsigned char)src[n]);
  dst[n] = '\0';
}

void setCallsign(char* dst, const char* src) {
  while (*src == ' ') src++;
  size_t n = strlen(src);
  while (n > 0 && src[n - 1] == ' ') n--;
  if (n > 9) n = 9;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

void copyTextField(char* dst, size_t dstSize, const char* src) {
  if (!dst || dstSize == 0) return;
  if (!src) src = "";
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

void setAircraftType(char* dst, size_t dstSize, const char* src) {
  if (!dst || dstSize == 0) return;
  dst[0] = '\0';
  if (!src) return;
  while (*src == ' ') src++;
  size_t n = strlen(src);
  while (n > 0 && src[n - 1] == ' ') n--;
  if (n == 0 || n >= dstSize) return;
  for (size_t i = 0; i < n; ++i) {
    unsigned char ch = (unsigned char)src[i];
    if (!isalnum(ch) && ch != '-' && ch != '_') return;
    dst[i] = (char)toupper(ch);
  }
  dst[n] = '\0';
}

// После 429 или ошибки сервера пауза растёт: 1, 2, 4 … до 15 минут.
void applyBackoff(SourceState& s, int httpCode) {
  if (httpCode == 403 || httpCode == 401 || httpCode == 402) {
    // 401/402/403 сами не проходят (нет доступа, неверный токен, кончились кредиты) — долго не долбим сервер.
    s.pauseMs = 1800000UL;
    s.pauseUntil = millis() + s.pauseMs;
    return;
  }
  if (httpCode == 429 || httpCode >= 500 || httpCode < 0) {
    s.pauseMs = (s.pauseMs == 0) ? 60000UL : min(s.pauseMs * 2, 900000UL);
    s.pauseUntil = millis() + s.pauseMs;
  }
}

void clearBackoff(SourceState& s) {
  s.pauseMs = 0;
  s.pauseUntil = 0;
}

bool sourcePaused(const SourceState& s) {
  return millis() < s.pauseUntil;
}

// Один борт — одна запись (ключ — ICAO). Побеждает более свежая позиция.
// Код ответчика: берём только 4 цифры, иначе пусто.
void setSquawk(char* dst, const char* src) {
  dst[0] = '\0';
  if (strlen(src) != 4) return;
  for (int i = 0; i < 4; i++) if (src[i] < '0' || src[i] > '7') return;
  strcpy(dst, src);
}

// Аварийные коды: угон (7500), потеря связи (7600), общая аварийная ситуация (7700).
bool isEmergencySquawk(const char* sq) {
  return strcmp(sq, "7500") == 0 || strcmp(sq, "7600") == 0 || strcmp(sq, "7700") == 0;
}

// Ключ объединения: ICAO у обеих записей — по ICAO; одинаковый fr24Id — тот же борт;
// если ICAO нет ни у одной — по fr24Id. Смешанные записи (у одной ICAO есть, у другой нет —
// типично FR24 Standard API против adsb.fi) объединяются по совпадению позывного и близости
// позиции: иначе один и тот же самолёт дублируется и «мигает» при смене источника.
bool sameAircraftKey(const Aircraft& a, const Aircraft& b) {
  const bool aIcao = a.icao[0] != '\0', bIcao = b.icao[0] != '\0';
  if (aIcao && bIcao) return strcmp(a.icao, b.icao) == 0;
  if (a.fr24Id[0] && b.fr24Id[0] && strcmp(a.fr24Id, b.fr24Id) == 0) return true;
  if (!aIcao && !bIcao) return a.fr24Id[0] != '\0' && strcmp(a.fr24Id, b.fr24Id) == 0;
  double ageDiff = fabs(a.ageS - b.ageS);
  // Нет позывного хотя бы у одной записи: сравниваем позиции, приведённые к текущему моменту,
  // и курс (если известен у обеих). Порог мал, чтобы не склеить два разных борта.
  if (!a.callsign[0] || !b.callsign[0]) {
    double la, lo, lb, lob;
    predictedPosition(a.lat, a.lon, a.speedMps, a.track, a.positionAt, la, lo);
    predictedPosition(b.lat, b.lon, b.speedMps, b.track, b.positionAt, lb, lob);
    double lim = 5.0 + (ageDiff > 60.0 ? (ageDiff - 60.0) * 0.3 : 0.0);
    if (lim > 20.0) lim = 20.0;
    if (distanceKm(la, lo, lb, lob) > lim) return false;
    if (a.trackKnown && b.trackKnown) {
      double dt = fabs(a.track - b.track);
      if (dt > 180.0) dt = 360.0 - dt;
      if (dt > 45.0) return false;
    }
    return true;
  }
  if (strcasecmp(a.callsign, b.callsign) != 0) return false;
  double maxKm = 8.0 + ageDiff * 0.3;   // ~1000 км/ч запас на разницу возраста позиций
  if (maxKm > 40.0) maxKm = 40.0;
  return distanceKm(a.lat, a.lon, b.lat, b.lon) <= maxKm;
}

// Лимит числа бортов по свободной памяти: чем меньше heap, тем меньше бортов храним.
int aircraftsDroppedByHeap = 0;
int aircraftsDroppedStale = 0;   // борта с устаревшей позицией, отброшенные при слиянии
int aircraftLimitByHeap() {
  const uint32_t freeHeap = ESP.getFreeHeap();
  if (freeHeap >= 30000) return MAX_AIRCRAFT;
  if (freeHeap >= 20000) return min(MAX_AIRCRAFT, 30);
  if (freeHeap >= 12000) return min(MAX_AIRCRAFT, 15);
  return min(MAX_AIRCRAFT, 8);
}

void upsertAircraft(const Aircraft& c) {
  for (int i = 0; i < mergedCount; i++) {
    if (!sameAircraftKey(merged[i], c)) continue;
    if (c.ageS < merged[i].ageS) {
      Aircraft old = merged[i];
      merged[i] = c;
      if (old.reportedAt > merged[i].reportedAt) merged[i].reportedAt = old.reportedAt;
      if (merged[i].speedMps < 0 && old.speedMps >= 0) merged[i].speedMps = old.speedMps;
      if (merged[i].altitudeM < 0 && old.altitudeM >= 0) merged[i].altitudeM = old.altitudeM;
      if (merged[i].icao[0] == '\0' && old.icao[0]) strcpy(merged[i].icao, old.icao);
      if (merged[i].fr24Id[0] == '\0' && old.fr24Id[0]) strcpy(merged[i].fr24Id, old.fr24Id);
      if (merged[i].callsign[0] == '\0') strcpy(merged[i].callsign, old.callsign);
      if (merged[i].squawk[0] == '\0') strcpy(merged[i].squawk, old.squawk);
      if (merged[i].aircraftType[0] == '\0') strcpy(merged[i].aircraftType, old.aircraftType);
      if (!merged[i].airlineName[0]) strcpy(merged[i].airlineName, old.airlineName);
      if (!merged[i].originName[0]) strcpy(merged[i].originName, old.originName);
      if (!merged[i].destinationName[0]) strcpy(merged[i].destinationName, old.destinationName);
      if (!merged[i].originCode[0]) strcpy(merged[i].originCode, old.originCode);
      if (!merged[i].destinationCode[0]) strcpy(merged[i].destinationCode, old.destinationCode);
      if (!merged[i].flightNumber[0]) strcpy(merged[i].flightNumber, old.flightNumber);
      if (!merged[i].flightStatus[0]) strcpy(merged[i].flightStatus, old.flightStatus);
      if (!isfinite(merged[i].verticalSpeedMps) && isfinite(old.verticalSpeedMps))
        merged[i].verticalSpeedMps = old.verticalSpeedMps;
      if (!merged[i].onGroundKnown && old.onGroundKnown) { merged[i].onGround = old.onGround; merged[i].onGroundKnown = true; }
      if (!merged[i].trackKnown && old.trackKnown) { merged[i].track = old.track; merged[i].trackKnown = true; }
    } else {
      if (c.reportedAt > merged[i].reportedAt) merged[i].reportedAt = c.reportedAt;
      if (merged[i].speedMps < 0 && c.speedMps >= 0) merged[i].speedMps = c.speedMps;
      if (merged[i].altitudeM < 0 && c.altitudeM >= 0) merged[i].altitudeM = c.altitudeM;
      if (merged[i].icao[0] == '\0' && c.icao[0]) strcpy(merged[i].icao, c.icao);
      if (merged[i].fr24Id[0] == '\0' && c.fr24Id[0]) strcpy(merged[i].fr24Id, c.fr24Id);
      if (merged[i].callsign[0] == '\0' && c.callsign[0] != '\0') strcpy(merged[i].callsign, c.callsign);
      if (merged[i].squawk[0] == '\0' && c.squawk[0] != '\0') strcpy(merged[i].squawk, c.squawk);
      if (merged[i].aircraftType[0] == '\0' && c.aircraftType[0] != '\0') strcpy(merged[i].aircraftType, c.aircraftType);
      if (!merged[i].airlineName[0] && c.airlineName[0]) strcpy(merged[i].airlineName, c.airlineName);
      if (!merged[i].originName[0] && c.originName[0]) strcpy(merged[i].originName, c.originName);
      if (!merged[i].destinationName[0] && c.destinationName[0]) strcpy(merged[i].destinationName, c.destinationName);
      if (!merged[i].originCode[0] && c.originCode[0]) strcpy(merged[i].originCode, c.originCode);
      if (!merged[i].destinationCode[0] && c.destinationCode[0]) strcpy(merged[i].destinationCode, c.destinationCode);
      if (!merged[i].flightNumber[0] && c.flightNumber[0]) strcpy(merged[i].flightNumber, c.flightNumber);
      if (!merged[i].flightStatus[0] && c.flightStatus[0]) strcpy(merged[i].flightStatus, c.flightStatus);
      if (!isfinite(merged[i].verticalSpeedMps) && isfinite(c.verticalSpeedMps))
        merged[i].verticalSpeedMps = c.verticalSpeedMps;
      if (!merged[i].onGroundKnown && c.onGroundKnown) { merged[i].onGround = c.onGround; merged[i].onGroundKnown = true; }
      if (!merged[i].trackKnown && c.trackKnown) { merged[i].track = c.track; merged[i].trackKnown = true; }
    }
    return;
  }
  // Выбранный борт никогда не отбрасываем и не вытесняем: иначе отслеживание сбрасывается.
  auto isSel = [](const Aircraft& x) { return aircraftIsSelected(x); };
  const bool newIsSel = isSel(c);
  // Сначала собираем пул кандидатов (до MAX_AIRCRAFT), а ограничение и
  // пространственное распределение применяем один раз после объединения источников.
  if (mergedCount < MAX_AIRCRAFT) { merged[mergedCount++] = c; return; }
  // Если пул заполнен, не вытесняем выбранный борт. Сначала вытесняем борта за пределами
  // текущего масштаба (их не видно), затем самых старых; новый борт заменяет худшего,
  // только если он «лучше» по тому же порядку.
  const int visRange = currentRangeKm();
  auto badness = [visRange](const Aircraft& x) { return (x.distanceKm > visRange ? 1000000.0 : 0.0) + x.ageS; };
  int worst = -1;
  for (int i = 0; i < mergedCount; i++) {
    if (isSel(merged[i])) continue;
    if (worst < 0 || badness(merged[i]) > badness(merged[worst]) ||
        (badness(merged[i]) == badness(merged[worst]) && merged[i].distanceKm > merged[worst].distanceKm)) worst = i;
  }
  if (worst >= 0 && (newIsSel || badness(c) < badness(merged[worst]) ||
      (badness(c) == badness(merged[worst]) && c.distanceKm < merged[worst].distanceKm))) merged[worst] = c;
  aircraftsDroppedByHeap++;
}

// 16 пространственных секторов: сетка 4×4 относительно центра и масштаба радара.
// Координаты за пределами текущего масштаба прижимаются к крайним ячейкам.
int aircraftRadarSector(const Aircraft& a, int rangeKm) {
  const double rad = 0.017453292519943295;
  const double northKm = (a.lat - cfgCenterLat) * 111.195;
  const double eastKm = (a.lon - cfgCenterLon) * 111.195 * cos(cfgCenterLat * rad);
  const double span = (rangeKm > 0 ? (double)rangeKm : 1.0);
  int cellX = (int)floor((eastKm / span + 1.0) * 2.0);
  int cellY = (int)floor((1.0 - northKm / span) * 2.0);
  cellX = constrain(cellX, 0, 3);
  cellY = constrain(cellY, 0, 3);
  return cellY * 4 + cellX;
}

// Сжимает пул до лимита с равномерным обходом секторов.
// Сначала сохраняется выбранный самолёт, затем по одному борту из каждого
// сектора; после первого круга свободные места автоматически переходят
// секторам, в которых ещё есть цели.
void limitAircraftSpatially(int rangeKm) {
  const int limit = min(48, aircraftLimitByHeap());
  if (mergedCount <= limit) return;
  const int originalCount = mergedCount;
  int write = 0;

  // Выбранный пользователем самолёт имеет приоритет.
  for (int i = 0; i < originalCount && write < limit; ++i) {
    if (!aircraftIsSelected(merged[i])) continue;
    if (i != write) { Aircraft tmp = merged[write]; merged[write] = merged[i]; merged[i] = tmp; }
    ++write;
  }

  // Round-robin: сначала по 1 цели на сектор, затем второй круг и т.д.
  // Внутри сектора: борта в пределах масштаба, затем уже показывавшиеся (чтобы набор не
  // «дребезжал» между циклами), затем более свежая позиция, затем меньшая дальность.
  auto wasShown = [](const Aircraft& x) {
    for (int k = 0; k < aircraftCount; ++k) if (sameAircraftKey(aircraft[k], x)) return true;
    return false;
  };
  auto betterThan = [&](const Aircraft& x, const Aircraft& y) {
    const bool xv = x.distanceKm <= rangeKm, yv = y.distanceKm <= rangeKm;
    if (xv != yv) return xv;
    const bool xs = wasShown(x), ys = wasShown(y);
    if (xs != ys) return xs;
    if (x.ageS != y.ageS) return x.ageS < y.ageS;
    return x.distanceKm < y.distanceKm;
  };
  bool progress = true;
  while (write < limit && progress) {
    progress = false;
    for (int sector = 0; sector < 16 && write < limit; ++sector) {
      int best = -1;
      for (int i = write; i < originalCount; ++i) {
        if (aircraftIsSelected(merged[i])) continue;
        if (aircraftRadarSector(merged[i], rangeKm) != sector) continue;
        if (best < 0 || betterThan(merged[i], merged[best])) best = i;
      }
      if (best < 0) continue;
      if (best != write) { Aircraft tmp = merged[write]; merged[write] = merged[best]; merged[best] = tmp; }
      ++write;
      progress = true;
    }
  }
  aircraftsDroppedByHeap += originalCount - write;
  mergedCount = write;
  Serial.printf("Пространственный лимит: %d/%d самолётов, секторов 4x4, отброшено %d\n",
                mergedCount, limit, originalCount - write);
}

// После смены масштаба ADS-B источники опрашиваются сразу (область запроса зависит от масштаба).
void forceAdsbDue() {
  srcAdsb.nextAt = 0;
  srcAirplanes.nextAt = 0;
  srcAdsbLol.nextAt = 0;
  srcAdsbOne.nextAt = 0;
}

// Новые настройки источников: сразу разрешаем опрос и сбрасываем паузы и токен.
void applySourcesChanged(bool credsChanged) {
  if (credsChanged) {
    accessToken = "";
    tokenReceivedAt = 0;
  }
  SourceState* all[] = {&srcOpenSky, &srcAdsb, &srcAirplanes, &srcAdsbLol, &srcAdsbOne, &srcFr24, &srcFlyItaly, &srcFr24s};
  for (int i = 0; i < 8; i++) {
    clearBackoff(*all[i]);
    all[i]->nextAt = 0;
  }
  lastUpdate = 0;
  lastApiError = "";
}

// ============================================================
// URL encoding для OAuth POST
// ============================================================

String urlEncode(const String& input) {
  const char hex[] = "0123456789ABCDEF";
  String out;

  for (size_t i = 0; i < input.length(); i++) {
    uint8_t c = (uint8_t)input[i];

    if ((c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0x0F];
    }
  }

  return out;
}

// ============================================================
// География
// ============================================================

double distanceKm(double lat1, double lon1,
                  double lat2, double lon2) {
  const double rad = 0.017453292519943295;
  double dLat = (lat2 - lat1) * rad;
  double dLon = (lon2 - lon1) * rad;

  double a = sin(dLat / 2) * sin(dLat / 2) +
             cos(lat1 * rad) * cos(lat2 * rad) *
             sin(dLon / 2) * sin(dLon / 2);

  if (a > 1.0) a = 1.0;

  return 6371.0 * 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
}

void projectToScreen(double lat, double lon, int &x, int &y) {
  const double kmPerDegree = 111.195;
  const double latRad = cfgCenterLat * 0.017453292519943295;

  double eastKm = (lon - cfgCenterLon) * kmPerDegree * cos(latRad);
  double northKm = (lat - cfgCenterLat) * kmPerDegree;

  double scale = (double)RADAR_R / currentRangeKm();

  x = CX + (int)round(eastKm * scale);
  y = CY - (int)round(northKm * scale);
}

// OpenSky обновляет позиции с задержкой. Между запросами прогнозируем движение
// по скорости и курсу, чтобы самолёты были видны движущимися на любом масштабе.
// Используем примитивные параметры вместо const Aircraft&: Arduino IDE может
// автоматически создать прототип функции раньше объявления struct Aircraft.
void predictedPosition(double aircraftLat, double aircraftLon,
                       double speedMps, double track,
                       unsigned long positionAt,
                       double &lat, double &lon) {
  lat = aircraftLat;
  lon = aircraftLon;
  unsigned long elapsedMs = millis() - positionAt;
  if (elapsedMs > 60000UL) elapsedMs = 60000UL; // не экстраполировать устаревшие данные бесконечно
  if (speedMps < 1.0 || !isfinite(track) || track < 0 || track > 360) return;
  double distance = speedMps * (elapsedMs / 1000.0) / 1000.0;
  double heading = track * 0.017453292519943295;
  double northKm = distance * cos(heading);
  double eastKm = distance * sin(heading);
  double cosLat = cos(lat * 0.017453292519943295);
  if (fabs(cosLat) < 0.1) cosLat = (cosLat < 0 ? -0.1 : 0.1);
  lat += northKm / 111.195;
  lon += eastKm / (111.195 * cosLat);
}

void clearAircraftTrails() {
  free(aircraftTrails);
  aircraftTrails = nullptr;
}

bool ensureAircraftTrails() {
  if (!aircraftTrails) aircraftTrails = (AircraftTrail*)calloc(MAX_AIRCRAFT, sizeof(AircraftTrail));
  return aircraftTrails != nullptr;
}

int findAircraftTrailIndex(const char* icao, uint32_t now) {
  if (!ensureAircraftTrails()) return -1;
  int freeSlot = -1;
  int oldest = 0;
  for (int i = 0; i < MAX_AIRCRAFT; ++i) {
    AircraftTrail& t = aircraftTrails[i];
    if (t.count && (uint32_t)(now - t.lastRecordedAt) > (uint32_t)cfgTrailDurationSec * 1000UL) {
      memset(&t, 0, sizeof(t));
    }
    if (t.count && strcmp(t.icao, icao) == 0) return i;
    if (!t.count && freeSlot < 0) freeSlot = i;
    if (t.lastRecordedAt < aircraftTrails[oldest].lastRecordedAt) oldest = i;
  }
  int chosen = (freeSlot >= 0) ? freeSlot : oldest;
  AircraftTrail& t = aircraftTrails[chosen];
  memset(&t, 0, sizeof(t));
  strncpy(t.icao, icao, sizeof(t.icao) - 1);
  t.icao[sizeof(t.icao) - 1] = '\0';
  return chosen;
}

void recordAircraftTrails() {
  if (!cfgTrailsEnabled) { clearAircraftTrails(); return; }
  const uint32_t now = (uint32_t)millis();
  for (int i = 0; i < aircraftCount; ++i) {
    const Aircraft& a = aircraft[i];
    if (!aircraftFresh(a) || aircraftHiddenByGroundFilter(a)) continue;
    if (a.icao[0] == '\0') continue;   // следы ведутся по ICAO; FR24 Standard без ICAO их не получает
    int trailIndex = findAircraftTrailIndex(a.icao, now);
    if (trailIndex < 0) continue;
    AircraftTrail& t = aircraftTrails[trailIndex];
    if (t.count && (uint32_t)(now - t.lastRecordedAt) < TRAIL_SAMPLE_INTERVAL_MS) continue;
    if (t.sampleSkip++ % TRAIL_KEEP_EVERY != 0) { t.lastRecordedAt = now; continue; }   // пропускаем две из трёх выборок
    double lat, lon;
    predictedPosition(a.lat, a.lon, a.speedMps, a.track, a.positionAt, lat, lon);
    if (t.count >= TRAIL_POINTS_MAX) {
      memmove(&t.points[0], &t.points[1], sizeof(AircraftTrailPoint) * (TRAIL_POINTS_MAX - 1));
      t.count = TRAIL_POINTS_MAX - 1;
    }
    AircraftTrailPoint& pt = t.points[t.count++];
    pt.lat = (float)lat; pt.lon = (float)lon; pt.at = now;
    t.lastRecordedAt = now;
  }
}

// ============================================================
// Вывод радара полосами без мигания.
// Весь кадр не заливается чёрным: каждая полоса собирается в маленьком спрайте
// и сразу выводится на экран. Полоса 240×H занимает 240·H·2 байт (H=30 — 14 КБ).
// Все функции рисования радара рисуют в экранных координатах через RadarCanvas,
// который сдвигает y на начало полосы.
// ============================================================

struct RadarCanvas {
  lgfx::LGFXBase* dst = &tft;     // спрайт полосы или дисплей (между кадрами — дисплей)
  int yOff = 0;                   // экранный y верхней строки полосы

  // Цвета передаются шаблоном, с тем же типом, что и раньше: uint16_t — это RGB565, int — как раньше.
  // Иначе LovyanGFX принял бы RGB565 за RGB888 и цвета поехали бы.
  template <typename C> void fillScreen(const C& c) { dst->fillScreen(c); }
  void setClipRect(int x, int y, int w, int h) { dst->setClipRect(x, y - yOff, w, h); }
  void clearClipRect() { dst->clearClipRect(); }
  void setTextDatum(textdatum_t d) { dst->setTextDatum(d); }
  template <typename F> void setFont(F f) { dst->setFont(f); }
  template <typename C1, typename C2> void setTextColor(const C1& fg, const C2& bg) { dst->setTextColor(fg, bg); }
  template <typename S> int32_t textWidth(const S& s) { return dst->textWidth(s); }
  template <typename C> void drawLine(int x0, int y0, int x1, int y1, const C& c) { dst->drawLine(x0, y0 - yOff, x1, y1 - yOff, c); }
  template <typename C> void drawCircle(int x, int y, int r, const C& c) { dst->drawCircle(x, y - yOff, r, c); }
  template <typename C> void fillCircle(int x, int y, int r, const C& c) { dst->fillCircle(x, y - yOff, r, c); }
  template <typename C> void fillRect(int x, int y, int w, int h, const C& c) { dst->fillRect(x, y - yOff, w, h, c); }
  template <typename C> void fillTriangle(int x0, int y0, int x1, int y1, int x2, int y2, const C& c) {
    dst->fillTriangle(x0, y0 - yOff, x1, y1 - yOff, x2, y2 - yOff, c);
  }
  template <typename C> void drawPixel(int x, int y, const C& c) { dst->drawPixel(x, y - yOff, c); }
  template <typename S, typename... R> void drawString(const S& s, int x, int y, R... rest) {
    dst->drawString(s, x, y - yOff, rest...);
  }
};

RadarCanvas radarCanvas;

// Постоянный рабочий буфер только для режима радара: 240x30 RGB565 = 14 400 байт.
// Создаётся один раз при первом кадре радара и освобождается при переходе в режим часов.
constexpr int RADAR_BAND_H = 30;
lgfx::LGFX_Sprite radarBandSprite(&tft);
bool radarBandSpriteTried = false;
bool radarBandSpriteOk = false;

bool ensureRadarBandSprite() {
  if (!radarBandSpriteTried) {
    radarBandSpriteTried = true;
    radarBandSprite.setColorDepth(16);
    radarBandSpriteOk = (radarBandSprite.createSprite(SCREEN_W, RADAR_BAND_H) != nullptr);
    Serial.printf("Спрайт радара %dx%d: %s (heap=%u, largest=%u)\n",
                  SCREEN_W, RADAR_BAND_H,
                  radarBandSpriteOk ? "постоянный" : "нет памяти, прямой вывод",
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  }
  return radarBandSpriteOk;
}

void releaseRadarBandSprite() {
  radarCanvas.dst = &tft;
  radarCanvas.yOff = 0;
  if (radarBandSpriteOk) radarBandSprite.deleteSprite();
  radarBandSpriteOk = false;
  radarBandSpriteTried = false;
}

// Полный кадр радара: сетка, самолёты (если нужно) и шапка с подписями.
void paintRadarScene(bool withAircraft) {
  drawRadarGrid(true);
  if (withAircraft) drawAircraft();
  drawHeaderFooter(lastTrafficCount);
}

void drawRadarFrame(bool withAircraft) {
  if (ensureRadarBandSprite()) {
    for (int y0 = 0; y0 < SCREEN_H; y0 += RADAR_BAND_H) {
      radarCanvas.dst = &radarBandSprite;
      radarCanvas.yOff = y0;
      paintRadarScene(withAircraft);
      radarBandSprite.pushSprite(0, y0);
    }
    radarCanvas.dst = &tft;
    radarCanvas.yOff = 0;
    return;
  }

  // Резервный режим при нехватке памяти: прямой вывод без буфера.
  radarCanvas.dst = &tft;
  radarCanvas.yOff = 0;
  paintRadarScene(withAircraft);
}

void drawAircraftTrails() {
  if (!cfgTrailsEnabled) { clearAircraftTrails(); return; }
  if (!aircraftTrails) return;
  const uint32_t now = (uint32_t)millis();
  const uint32_t maxAge = (uint32_t)cfgTrailDurationSec * 1000UL;
  for (int i = 0; i < MAX_AIRCRAFT; ++i) {
    AircraftTrail& t = aircraftTrails[i];
    if (t.count < 2) continue;
    if (cfgHideGroundAircraft) {
      bool groundFiltered = false;
      for (int k = 0; k < aircraftCount; ++k) {
        if (aircraft[k].icao[0] && strcmp(aircraft[k].icao, t.icao) == 0 &&
            aircraftHiddenByGroundFilter(aircraft[k])) { groundFiltered = true; break; }
      }
      if (groundFiltered) continue;
    }
    if (trackingHides(t.icao)) continue;
    for (int j = 1; j < t.count; ++j) {
      const AircraftTrailPoint& a = t.points[j - 1];
      const AircraftTrailPoint& b = t.points[j];
      uint32_t ageA = (uint32_t)(now - a.at);
      uint32_t ageB = (uint32_t)(now - b.at);
      if (ageA > maxAge || ageB > maxAge) continue;
      int x1, y1, x2, y2;
      projectToScreen(a.lat, a.lon, x1, y1);
      projectToScreen(b.lat, b.lon, x2, y2);
      int dx1 = x1 - CX, dy1 = y1 - CY, dx2 = x2 - CX, dy2 = y2 - CY;
      if (dx1 * dx1 + dy1 * dy1 > (RADAR_R - 2) * (RADAR_R - 2) ||
          dx2 * dx2 + dy2 * dy2 > (RADAR_R - 2) * (RADAR_R - 2)) continue;
      // Без затухания: один цвет на весь след, без точек на концах.
      radarCanvas.drawLine(x1, y1, x2, y2, C_CYAN);
    }
  }
}

// ============================================================
// Рисование базового экрана
// ============================================================

// ============================================================
// Карта под радаром: границы, побережья, реки и озёра (Natural Earth, public domain).
// Данные — radar_map_data.h, весь мир. Рисуется до сетки, поэтому самолёты и надписи поверх карты.
// Вывод полосами: карта перерисовывается в каждой полосе, поэтому выбор видимых участков
// делается по коробке каждой линии, а не по всем точкам.
// ============================================================

// Отрезок экранных координат обрезается по окружности радара и рисуется тёмно-синим.
void drawMapSegmentInRadar(float x0, float y0, float x1, float y1) {
  const float dx = x1 - x0, dy = y1 - y0;
  const float a = dx * dx + dy * dy;
  if (a <= 0.0f) return;
  const float px = x0 - CX, py = y0 - CY;
  const float b = 2.0f * (px * dx + py * dy);
  const float c = px * px + py * py - (float)RADAR_R * (float)RADAR_R;
  const float disc = b * b - 4.0f * a * c;
  if (disc < 0.0f) return;
  const float sq = sqrtf(disc);
  float t0 = (-b - sq) / (2.0f * a);
  float t1 = (-b + sq) / (2.0f * a);
  if (t0 < 0.0f) t0 = 0.0f;
  if (t1 > 1.0f) t1 = 1.0f;
  if (t0 >= t1) return;
  radarCanvas.drawLine((int)lroundf(x0 + dx * t0), (int)lroundf(y0 + dy * t0),
                       (int)lroundf(x0 + dx * t1), (int)lroundf(y0 + dy * t1), C_MAP_BLUE);
}

// Пересекается ли диапазон долгот коробки [lo,hi] с видимым [v0,v1] с учётом перехода через 180°.
bool mapLonOverlaps(int lo, int hi, int v0, int v1) {
  for (int shift = -36000; shift <= 36000; shift += 36000) {
    if (hi + shift >= v0 && lo + shift <= v1) return true;
  }
  return false;
}

void drawRadarMap() {
  if (!cfgMapEnabled) return;

  // Масштаб: тот же, что в projectToScreen, но коэффициенты считаются один раз.
  const float rangeKm = (float)currentRangeKm();
  const float pxPerKm = (float)RADAR_R / rangeKm;
  const float latRad = (float)cfgCenterLat * 0.017453292519943295f;
  const float kmPer100th = 1.11195f;                       // км на 0.01° широты
  const float pxPerLat = pxPerKm * kmPer100th;             // пикселей на 0.01° широты
  const float pxPerLon = pxPerKm * kmPer100th * cosf(latRad);  // пикселей на 0.01° долготы

  const int cLatI = (int)lroundf(cfgCenterLat * 100.0);
  const int cLonI = (int)lroundf(cfgCenterLon * 100.0);

  // Видимая область в сотых долях градуса, с запасом 0.2°.
  const float cosLat = fmaxf(0.2f, cosf(latRad));
  const int marginLat = (int)(rangeKm / kmPer100th) + 20;
  const int marginLon = (int)(rangeKm / (kmPer100th * cosLat)) + 20;
  const int vLat0 = cLatI - marginLat, vLat1 = cLatI + marginLat;
  const int vLon0 = cLonI - marginLon, vLon1 = cLonI + marginLon;

  const float xMin = CX - RADAR_R, xMax = CX + RADAR_R;
  const float yMin = CY - RADAR_R, yMax = CY + RADAR_R;

  uint32_t idx = 0;
  for (uint16_t run = 0; run < MAP_RUN_COUNT; run++) {
    const uint16_t n = MAP_RUN_LEN[run];
    const int16_t* box = MAP_RUN_BOX[run];  // minLat, maxLat, minLon, maxLon
    const bool visible = box[1] >= vLat0 && box[0] <= vLat1 && mapLonOverlaps(box[2], box[3], vLon0, vLon1);
    if (!visible) {
      idx += n;
      continue;
    }
    float prevX = 0.0f, prevY = 0.0f;
    for (uint16_t i = 0; i < n; i++, idx++) {
      int dLon = (int)MAP_PTS[idx][1] - cLonI;
      if (dLon > 18000) dLon -= 36000;         // кратчайший путь через 180°
      if (dLon < -18000) dLon += 36000;
      const float x = CX + dLon * pxPerLon;
      const float y = CY - ((int)MAP_PTS[idx][0] - cLatI) * pxPerLat;
      if (i > 0 &&
          !(fmaxf(prevX, x) < xMin || fminf(prevX, x) > xMax ||
            fmaxf(prevY, y) < yMin || fminf(prevY, y) > yMax)) {
        drawMapSegmentInRadar(prevX, prevY, x, y);
      }
      prevX = x;
      prevY = y;
    }
  }
}

// Крупные аэропорты мира (radar_airports_data.h): точка и IATA-код.
// Рисуется после карты и до сетки, поэтому самолёты и надписи самолётов поверх.
void drawRadarAirports() {
  if (!cfgAirportsEnabled) return;
  const bool showLabels = currentRangeKm() <= AIRPORT_LABEL_MAX_KM;
  const int limit = (RADAR_R - 4) * (RADAR_R - 4);
  radarCanvas.setFont((const lgfx::IFont*)&fonts::Font0);
  radarCanvas.setTextDatum(textdatum_t::middle_left);
  for (uint16_t i = 0; i < LARGE_AIRPORT_COUNT; i++) {
    const LargeAirport &a = LARGE_AIRPORTS[i];
    int x = 0, y = 0;
    projectToScreen(a.latE5 / 100000.0, a.lonE5 / 100000.0, x, y);
    const int dx = x - CX, dy = y - CY;
    if (dx * dx + dy * dy > limit) continue;
    const bool isCurrent = cfgAirportCode.equals(a.iata);
    const uint16_t color = isCurrent ? C_YELLOW : C_GRAY;
    radarCanvas.drawLine(x - 2, y, x + 2, y, color);
    radarCanvas.drawLine(x, y - 2, x, y + 2, color);
    if (showLabels) {
      radarCanvas.setTextColor(color, C_BG);
      radarCanvas.drawString(a.iata, x + 4, y);
    }
  }
  radarCanvas.setFont(nullptr);
  radarCanvas.setTextDatum(textdatum_t::middle_center);
}

void drawRadarGrid(bool full) {
  // При полном поле самолёты могут оказаться под заголовком и нижними надписями.
  // Поэтому очищаем и заново рисуем весь кадр, чтобы не оставались следы от старых позиций.
  (void)full;
  radarCanvas.fillScreen(C_BG);
  staticDirty = true;

  // Сетка ограничена размерами дисплея; физическая форма панели — круглая.
  radarCanvas.setTextDatum(textdatum_t::middle_center);
  radarCanvas.setClipRect(0, DYN_Y0, SCREEN_W, DYN_H);

  // Карта под сеткой и самолётами.
  drawRadarMap();
  drawRadarAirports();

  // Окружности дальности
  for (int i = 1; i <= 3; i++) {
    int r = RADAR_R * i / 3;
    radarCanvas.drawCircle(CX, CY, r, C_DARKGRN);
  }

  // Главные направления
  radarCanvas.drawLine(CX - RADAR_R, CY, CX + RADAR_R, CY, C_DARKGRN);
  radarCanvas.drawLine(CX, CY - RADAR_R, CX, CY + RADAR_R, C_DARKGRN);

  // Центральная точка — маленькая и приглушённая
  radarCanvas.fillCircle(CX, CY, 1, 0x4208);

  radarCanvas.clearClipRect();
}

// Верхний регистр для ASCII и кириллицы в UTF-8 (а–я → А–Я, ё → Ё). Длина в байтах не меняется.
String toUpperRu(const String& s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (c >= 'a' && c <= 'z') { out += (char)(c - 32); continue; }
    if (c == 0xD0 && i + 1 < s.length()) {
      uint8_t d = (uint8_t)s[i + 1];
      if (d >= 0xB0 && d <= 0xBF) { out += (char)0xD0; out += (char)(d - 0x20); i++; continue; }  // а–п
    }
    if (c == 0xD1 && i + 1 < s.length()) {
      uint8_t d = (uint8_t)s[i + 1];
      if (d >= 0x80 && d <= 0x8F) { out += (char)0xD0; out += (char)(d + 0x20); i++; continue; } // р–я
      if (d == 0x91) { out += (char)0xD0; out += (char)0x81; i++; continue; }                     // ё → Ё
    }
    out += (char)c;
  }
  return out;
}

// Сдвиг между буквами: русский вариант — плотнее (−2 px), английский (мелкий шрифт) — без сжатия.
int compactCityKern() {
  return (cfgLang == 1) ? 0 : 2;
}

// Считает ширину UTF-8 строки с уменьшенным межбуквенным интервалом.
int compactCityWidth(const String &text) {
  int total = 0;
  int chars = 0;
  for (size_t i = 0; i < text.length();) {
    uint8_t c = (uint8_t)text[i];
    size_t n = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
    if (i + n > text.length()) n = 1;
    String glyph = text.substring(i, i + n);
    total += radarCanvas.textWidth(glyph);
    chars++;
    i += n;
  }
  if (chars > 1) total -= compactCityKern() * (chars - 1);
  return total;
}

void drawCompactCity(const String &text, int centerX, int centerY) {
  int x = centerX - compactCityWidth(text) / 2;
  radarCanvas.setTextDatum(textdatum_t::middle_left);
  for (size_t i = 0; i < text.length();) {
    uint8_t c = (uint8_t)text[i];
    size_t n = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
    if (i + n > text.length()) n = 1;
    String glyph = text.substring(i, i + n);
    radarCanvas.drawString(glyph, x, centerY);
    x += radarCanvas.textWidth(glyph) - compactCityKern();
    i += n;
  }
  radarCanvas.setTextDatum(textdatum_t::middle_center);
}

void drawHeaderFooter(int count) {
  // При отслеживании выбранного самолёта счётчик показывает только его (0 или 1), а не все борта.
  if (cfgTrackSelected) count = trackedAircraftVisible() ? 1 : 0;
  static String lastCity, lastScale, lastTraffic;
  const bool force = staticDirty;
  staticDirty = false;
  radarCanvas.clearClipRect();
  radarCanvas.setTextDatum(textdatum_t::middle_center);

  // Навигационные буквы рисуются после самолётов, чтобы оставаться поверх карты.
  radarCanvas.setFont(nullptr);
  radarCanvas.setTextColor(C_GRAY, C_BG);
  radarCanvas.drawString("N", CX, 10, 2);
  radarCanvas.drawString("S", CX, 202, 2);
  radarCanvas.drawString("W", 23, CY, 2);
  radarCanvas.drawString("E", 216, CY, 2);

  // Название города: уменьшенный межбуквенный интервал и сокращение длинных названий.
  // Английские названия — меньшим шрифтом (ASCII), русские — как раньше.
  radarCanvas.setFont(cfgLang == 1 ? (const lgfx::IFont*)&fonts::Font0 : (const lgfx::IFont*)&fonts::lgfxJapanGothic_12);
  String cityLabel = displayCityName(cfgCity);
  cityLabel.trim();
  cityLabel = toUpperRu(cityLabel);
  const size_t cityFullLen = cityLabel.length();
  const int cityMaxWidth = 188;
  while (cityLabel.length() > 3 && compactCityWidth(cityLabel) > cityMaxWidth) {
    cityLabel.remove(cityLabel.length() - 1);
    while (cityLabel.length() > 0 && cityLabel.endsWith(" ")) {
      cityLabel.remove(cityLabel.length() - 1);
    }
  }
  if (cityLabel.length() != cityFullLen && cityLabel.length() > 3) {
    while (cityLabel.length() > 3 && compactCityWidth(cityLabel + "...") > cityMaxWidth) {
      cityLabel.remove(cityLabel.length() - 1);
    }
    cityLabel += "...";
  }
  if (force || cityLabel != lastCity) {
    radarCanvas.fillRect(24, 17, 192, 11, C_BG);
    radarCanvas.setTextColor(C_CYAN, C_BG);
    drawCompactCity(cityLabel, CX, 23);
    lastCity = cityLabel;
  }
  radarCanvas.setFont(nullptr);

  // Масштаб расположен ниже подписей самолётов, над счётчиком трафика.
  String scaleText = rangeText(currentRangeKm());
  if (force || scaleText != lastScale) {
    radarCanvas.fillRect(88, 211, 64, 12, C_BG);
    radarCanvas.setTextColor(C_SCALE_GREEN, C_BG);
    radarCanvas.drawString(scaleText, CX, 216, 1);
    lastScale = scaleText;
  }

  // Счётчик трафика и номер прошивки (она частично лежит под счётчиком, поэтому рисуются вместе).
  String trafficLine = (cfgAirportCode.length() ? cfgAirportCode + " " : "") + "TR: " + String(count);
  if (force || trafficLine != lastTraffic) {
    radarCanvas.fillRect(25, 220, 190, 19, C_BG);
    radarCanvas.setTextColor(C_GREEN, C_BG);
    radarCanvas.drawString(trafficLine, CX, 230, 2);

    radarCanvas.setTextDatum(textdatum_t::middle_left);
    radarCanvas.setTextColor(C_GRAY, C_BG);
    radarCanvas.drawString("v" FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION, 3, 230, 1);
    radarCanvas.setTextDatum(textdatum_t::middle_center);
    lastTraffic = trafficLine;
  }
}

void drawFullBase() {
  staticDirty = true;
  drawRadarFrame(false);
}

// ============================================================
// Самолёт — силуэт на основе SVG пользователя, цвет #F8C024
// ============================================================

void rotatePoint(float lx, float ly, float headingDeg,
                 int &x, int &y) {
  const float a = headingDeg * 0.017453292519943295f;
  const float rx = lx * cosf(a) - ly * sinf(a);
  const float ry = lx * sinf(a) + ly * cosf(a);
  x = (int)lroundf(rx);
  y = (int)lroundf(ry);
}

// Каждая запись — закрашенный отрезок одной строки исходного SVG 24×24.
// Перенос координат поворачивает SVG-силуэт носом вверх; далее применяется курс борта.
struct AircraftSvgSpan { uint8_t row, x0, x1; };
static const AircraftSvgSpan AIRCRAFT_SVG_SPANS[] = {
  {1, 9, 9}, {2, 8, 10}, {3, 8, 11}, {4, 9, 11},
  {5, 9, 12}, {6, 10, 13}, {7, 0, 1}, {7, 10, 14},
  {8, 0, 2}, {8, 11, 14}, {9, 1, 3}, {9, 11, 15},
  {10, 1, 22}, {11, 1, 23}, {12, 1, 23}, {13, 1, 22},
  {14, 1, 3}, {14, 11, 15}, {15, 0, 2}, {15, 11, 14},
  {16, 0, 1}, {16, 10, 14}, {17, 10, 13}, {18, 9, 12},
  {19, 9, 11}, {20, 8, 11}, {21, 8, 10}
};
static constexpr float AIRCRAFT_ICON_SCALE = 0.72f;
static constexpr uint16_t C_AIRCRAFT_SVG = 0xFE04; // RGB565, близко к #F8C024

float aircraftIconSizeFactor() {
  if (cfgAircraftIconSize == 1) return 0.75f;
  if (cfgAircraftIconSize == 3) return 1.30f;
  return 1.0f;
}

void drawAircraftSymbol(int x, int y, double track) {
  if (!isfinite(track) || track < 0 || track > 360) track = 0;
  const float sizeFactor = aircraftIconSizeFactor();

  // Красный четырёхвершинный силуэт: острый нос, два острых задних угла
  // и острый V-образный вырез по центру задней стороны. Поворот по курсу.
  // Заливаем два треугольника с общей диагональю «нос — вершина выреза»:
  // так получается вогнутый четырёхугольник без округлений и ступенек.
  if (cfgAircraftIcon == 1) {
    int tipX, tipY, leftX, leftY, notchX, notchY, rightX, rightY;
    int lineEndX, lineEndY;
    rotatePoint(0.0f, -8.5f * sizeFactor, (float)track, tipX, tipY);
    rotatePoint(-6.2f * sizeFactor, 6.0f * sizeFactor, (float)track, leftX, leftY);
    rotatePoint(0.0f, 2.5f * sizeFactor, (float)track, notchX, notchY);
    rotatePoint(6.2f * sizeFactor, 6.0f * sizeFactor, (float)track, rightX, rightY);
    rotatePoint(0.0f, -(8.5f * sizeFactor + 15.0f), (float)track, lineEndX, lineEndY);
    radarCanvas.drawLine(x + tipX, y + tipY, x + lineEndX, y + lineEndY, C_LAVENDER);
    radarCanvas.fillTriangle(x + tipX, y + tipY, x + leftX, y + leftY,
                     x + notchX, y + notchY, C_RED);
    radarCanvas.fillTriangle(x + tipX, y + tipY, x + notchX, y + notchY,
                     x + rightX, y + rightY, C_RED);
    return;
  }

  // Отрисовка строками быстрее и компактнее, чем программный поворот SVG/bitmap.
  // Пиксельный центр исходного 24×24 SVG — (12,12). Нос SVG направлен вправо,
  // поэтому преобразование x'=y, y'=-x разворачивает его вверх (на север).
  const float iconScale = AIRCRAFT_ICON_SCALE * sizeFactor;
  const size_t spanCount = sizeof(AIRCRAFT_SVG_SPANS) / sizeof(AIRCRAFT_SVG_SPANS[0]);
  for (size_t i = 0; i < spanCount; ++i) {
    const AircraftSvgSpan &span = AIRCRAFT_SVG_SPANS[i];
    const float lx = ((float)span.row + 0.5f - 12.0f) * iconScale;
    const float lyNose = -((float)span.x1 + 0.5f - 12.0f) * iconScale;
    const float lyTail = -((float)span.x0 + 0.5f - 12.0f) * iconScale;
    int x1, y1, x2, y2;
    rotatePoint(lx, lyNose, (float)track, x1, y1);
    rotatePoint(lx, lyTail, (float)track, x2, y2);
    radarCanvas.drawLine(x + x1, y + y1, x + x2, y + y2, C_AIRCRAFT_SVG);
  }

  // Для силуэта сохраняем фиолетовую линию курса перед носом.
  int noseX, noseY, lineEndX, lineEndY;
  rotatePoint(0, -8.5f * sizeFactor, (float)track, noseX, noseY);
  rotatePoint(0, -18.5f * sizeFactor, (float)track, lineEndX, lineEndY);
  radarCanvas.drawLine(x + noseX, y + noseY, x + lineEndX, y + lineEndY, C_LAVENDER);
}

// ============================================================
// Подписи самолётов
// ============================================================

// Коды аэропортов из кэша маршрутов (заполняется при выборе борта или запросе маршрута).
// Строка маршрута имеет вид «OVB, Novosibirsk → DYU, Dushanbe».
bool routeCodesFromCache(const char* rawCallsign, char* dep, size_t depN, char* arr, size_t arrN) {
  String cs;
  for (const char* c = rawCallsign; *c; ++c) {
    if (isalnum((unsigned char)*c)) cs += (char)toupper((unsigned char)*c);
  }
  if (cs.length() < 3) return false;
  for (int i = 0; i < 16; ++i) {
    const RouteCacheEntry& e = gRouteCache[i];
    if (!e.valid || !e.route[0] || strcmp(e.callsign, cs.c_str()) != 0) continue;
    const String r = String(e.route);
    const int arrowPos = r.indexOf("\xE2\x86\x92");   // стрелка «→» в UTF-8
    if (arrowPos < 0) return false;
    auto codeOf = [](String part) {
      part.trim();
      const int comma = part.indexOf(',');
      if (comma >= 0) part = part.substring(0, comma);
      part.trim();
      return part;
    };
    const String d = codeOf(r.substring(0, arrowPos));
    const String a2 = codeOf(r.substring(arrowPos + 3));
    strncpy(dep, d.c_str(), depN - 1); dep[depN - 1] = 0;
    strncpy(arr, a2.c_str(), arrN - 1); arr[arrN - 1] = 0;
    return d.length() > 0 || a2.length() > 0;
  }
  return false;
}

void drawAircraftLabels() {
  // Сортируем индексы по расстоянию: сначала ближайшие борта
  int indexes[MAX_AIRCRAFT];

  for (int i = 0; i < aircraftCount; i++) indexes[i] = i;

  for (int i = 0; i < aircraftCount; i++) {
    for (int j = i + 1; j < aircraftCount; j++) {
      if (aircraft[indexes[j]].distanceKm <
          aircraft[indexes[i]].distanceKm) {
        int tmp = indexes[i];
        indexes[i] = indexes[j];
        indexes[j] = tmp;
      }
    }
  }

  // Не перегружаем маленький экран подписями
  int labels = aircraftCount;   // скрытые фильтрами борта не должны занимать место подписей
  int drawnLabels = 0;
  const bool avi = (cfgLabelUnits == 1);

  for (int n = 0; n < labels && drawnLabels < cfgMaxLabels; n++) {
    Aircraft &a = aircraft[indexes[n]];
    if (!aircraftFresh(a) || aircraftHiddenByGroundFilter(a)) continue;
    if (trackingHidesAircraft(a)) continue;
    if (a.distanceKm > currentRangeKm()) continue;

    int x, y;
    double drawLat, drawLon;
    predictedPosition(a.lat, a.lon, a.speedMps, a.track, a.positionAt, drawLat, drawLon);
    projectToScreen(drawLat, drawLon, x, y);

    // Выбранный самолёт подписываем всегда: у края экрана подпись сдвигаем внутрь, а не пропускаем.
    const bool isSelected = aircraftIsSelected(a);
    if (isSelected) {
      x = constrain(x, 12, 228);
      y = constrain(y, 24, 215);
    } else if (x < 10 || x > 230 || y < 22 || y > 217) {
      continue;
    }
    ++drawnLabels;

    // Строки подписи по выбору в настройках источников
    String lines[12];
    uint16_t cols[12];
    int nl = 0;
    if (cfgLabelMask & 1) {
      String cs = a.callsign;
      cs.trim();
      if (cs.length() == 0) cs = "NO CALLSIGN";
      if (cs.length() > 10) cs = cs.substring(0, 10);
      lines[nl] = cs; cols[nl++] = C_WHITE;
    }
    if (cfgShowAircraftType && a.aircraftType[0]) {
      lines[nl] = String(a.aircraftType); cols[nl++] = C_CYAN;
    }
    if (cfgShowFlightNumber && a.flightNumber[0] && strcmp(a.flightNumber, a.callsign) != 0) {
      String fn = String(a.flightNumber); fn.trim();
      if (fn.length() > 15) fn = fn.substring(0, 15);
      if (fn.length()) { lines[nl] = fn; cols[nl++] = C_LAVENDER; }
    }
    if (cfgShowRegistration && a.registration[0]) {
      lines[nl] = String(a.registration); cols[nl++] = C_CYAN;
    }
    if ((cfgLabelMask & 2) && a.altitudeM >= 0) {
      if (avi) {
        char b[12];
        snprintf(b, sizeof b, "FL%03d", (int)lround(a.altitudeM * 3.28084 / 100.0));
        lines[nl] = String(b);
      } else {
        lines[nl] = String(a.altitudeM / 1000.0, 1) + "km";
      }
      cols[nl++] = C_YELLOW;
    }
    if ((cfgLabelMask & 4) && a.speedMps >= 0) {
      if (avi) lines[nl] = String((int)lround(a.speedMps * 1.943844)) + "kt";
      else lines[nl] = String((int)lround(a.speedMps * 3.6)) + "km/h";
      cols[nl++] = C_GREEN;
    }
    if ((cfgLabelMask & 8) && a.trackKnown) {
      lines[nl] = "HDG " + String((int)lround(a.track));
      cols[nl++] = C_BLUE;
    }
    if (cfgLabelMask & 16) {
      if (avi) lines[nl] = String((int)lround(a.distanceKm / 1.852)) + "nm";
      else lines[nl] = String((int)lround(a.distanceKm)) + "km";
      cols[nl++] = C_ORANGE;
    }
    if (cfgLabelMask & 32) {
      String address = a.icao[0] ? String(a.icao) : String();
      if (address.length()) { lines[nl] = toUpperRu(address); cols[nl++] = C_GRAY; }
    }
    if (cfgLabelMask & 64) {
      char dep[8] = "", arr[8] = "";
      if (a.originCode[0]) strncpy(dep, a.originCode, sizeof(dep) - 1);
      if (a.destinationCode[0]) strncpy(arr, a.destinationCode, sizeof(arr) - 1);
      if (dep[0] && arr[0]) {
        lines[nl] = String(dep[0] ? dep : "???") + " > " + String(arr[0] ? arr : "???");
        cols[nl++] = C_LAVENDER;
      }
    }
    if (cfgShowGroundLabel && a.onGroundKnown) {
      lines[nl] = a.onGround ? "GROUND" : "AIRBORNE"; cols[nl++] = C_ORANGE;
    }
    if (cfgShowAgeLabel && a.positionAgeKnown) {
      lines[nl] = "AGE " + String((int)lround(a.ageS)) + "s"; cols[nl++] = C_GRAY;
    }
    if (nl == 0) continue;

    int labelFont = cfgLabelFont;
    if (nl >= 11 && labelFont == 4) labelFont = 2;
    const int lineStep = (labelFont == 1) ? 10 : (labelFont == 2) ? 14 : 21;
    const int fontHalfHeight = (labelFont == 1) ? 4 : (labelFont == 2) ? 7 : 12;

    // Для крупных букв переносим подписи левее уже до того, как они упрутся в край.
    bool flip = false;
    int labelX = x + 12;
    const int rightThreshold = (labelFont == 1) ? 205 : (labelFont == 2) ? 187 : 160;
    if (labelX > rightThreshold) { labelX = x - 14; flip = true; }

    int labelY = y - lineStep;
    if (labelY < fontHalfHeight + 8) labelY = y + lineStep;

    // Учитываем выбранный межстрочный интервал и высоту шрифта.
    const int minFirst = fontHalfHeight + 3;
    const int maxLast = SCREEN_H - fontHalfHeight - 22;
    const int maxFirst = maxLast - lineStep * (nl - 1);
    if (labelY > maxFirst) labelY = maxFirst;
    if (labelY < minFirst) labelY = minFirst;

    radarCanvas.setTextDatum(flip ? textdatum_t::middle_right : textdatum_t::middle_left);
    for (int k = 0; k < nl; k++) {
      radarCanvas.setTextColor(cols[k], C_BG);
      radarCanvas.drawString(lines[k], labelX, labelY + lineStep * k, labelFont);
    }
  }

  radarCanvas.setTextDatum(textdatum_t::middle_center);
}

// ============================================================
// Рисование всех полученных бортов
// ============================================================

// Пунктирный квадрат для выделения выбранного самолёта.
// Рисуем точечными отрезками, чтобы не добавлять графические зависимости.
void drawDashedSquare(int centerX, int centerY, int halfSize, uint16_t color) {
  const int dashLength = 4;
  const int gapLength = 3;
  const int patternLength = dashLength + gapLength;
  for (int offset = 0; offset <= halfSize * 2; ++offset) {
    if ((offset % patternLength) < dashLength) {
      const int x = centerX - halfSize + offset;
      const int y = centerY - halfSize + offset;
      radarCanvas.drawPixel(x, centerY - halfSize, color);
      radarCanvas.drawPixel(x, centerY + halfSize, color);
      radarCanvas.drawPixel(centerX - halfSize, y, color);
      radarCanvas.drawPixel(centerX + halfSize, y, color);
    }
  }
}

// Красная точка у физического края круглого дисплея в направлении борта вне масштаба.
void drawEdgeMarker(int dx, int dy, bool selected) {
  float len = sqrtf((float)(dx * dx + dy * dy));
  if (len < 1.0f) return;
  const float screenEdgeRadius = ((SCREEN_W < SCREEN_H) ? SCREEN_W : SCREEN_H) * 0.5f - 5.0f;
  int ex = CX + (int)roundf(dx * screenEdgeRadius / len);
  int ey = CY + (int)roundf(dy * screenEdgeRadius / len);
  if (selected) {
    drawDashedSquare(ex, ey, 9, C_ORANGE);
  }
  radarCanvas.fillCircle(ex, ey, 3, C_RED);
}

void drawAircraft() {
  radarCanvas.setClipRect(0, 0, SCREEN_W, SCREEN_H);
  drawAircraftTrails();
  for (int i = 0; i < aircraftCount; i++) {
    if (!aircraftFresh(aircraft[i])) continue;
    if (aircraftHiddenByGroundFilter(aircraft[i])) continue;
    if (trackingHidesAircraft(aircraft[i])) continue;
    int x, y;
    double drawLat, drawLon;
    predictedPosition(aircraft[i].lat, aircraft[i].lon, aircraft[i].speedMps,
                      aircraft[i].track, aircraft[i].positionAt, drawLat, drawLon);
    aircraft[i].distanceKm = distanceKm(cfgCenterLat, cfgCenterLon, drawLat, drawLon);
    projectToScreen(drawLat, drawLon, x, y);

    // Значки рисуем только в пределах экрана и окружности
    int dx = x - CX;
    int dy = y - CY;
    const bool isSelectedAircraft = aircraftIsSelected(aircraft[i]);

    if (dx * dx + dy * dy > (RADAR_R - 2) * (RADAR_R - 2)) {
      if (EDGE_MARKERS_ENABLED) drawEdgeMarker(dx, dy, isSelectedAircraft);
      continue;
    }

    // Разрешаем значкам доходить до верхней и нижней части экрана под текстом.
    if (x < 0 || x >= SCREEN_W || y < 0 || y >= SCREEN_H) continue;

    if (isSelectedAircraft) {
      // Квадрат не вращается вместе с самолётом; размер подстраивается под значок.
      const int selectedHalfSize = (int)lroundf(11.0f * aircraftIconSizeFactor()) + 2;
      drawDashedSquare(x, y, selectedHalfSize, C_ORANGE);
    }
    if (isEmergencySquawk(aircraft[i].squawk)) {
      // Аварийный код: залитый красный кружок под значком и сам код над ним.
      const int emR = (int)lroundf(12.0f * aircraftIconSizeFactor()) + 6;
      radarCanvas.fillCircle(x, y, emR, 0xF800);
      radarCanvas.setFont(&fonts::Font0);
      radarCanvas.setTextColor(C_WHITE, C_BG);
      radarCanvas.setTextDatum(textdatum_t::middle_center);
      radarCanvas.drawString(String(aircraft[i].squawk), x, y - emR - 8);
      radarCanvas.setFont(nullptr);
    }
    drawAircraftSymbol(x, y, aircraft[i].track);
  }

  drawAircraftLabels();
  radarCanvas.clearClipRect();
}

// Перерисовка радара. full=false — без закраски всего экрана (нет мерцания надписей).
void drawRadarScreen(bool full) {
  (void)full;  // кадр всегда выводится полосами целиком, поэтому различие full/не full больше не нужно
  if (clockMode) return;      // в режиме часов радар не рисуем поверх часов (например, из fetchAndDrawFlights)
  // Пока пункт «Случайный/Домашний» или «АВТО» ждёт подтверждения, обновление данных не должно стирать его экран.
  if (!clockMode && !pendingScreenDirty) {
    if (randomSelectPending) { drawRandomAptScreen(airportPickIsHome); return; }
    if (scaleSelectPending) { drawScaleAutoScreen(); return; }
  }
  drawRadarFrame(true);
}

// ============================================================
// Получение OAuth-токена OpenSky
// ============================================================

// ============================================================
// Сетевые запросы в отдельной задаче (1.1.48)
// HTTPClient блокирует выполнение на время ответа (до 8–15 с). Чтобы веб-интерфейс не зависал,
// запрос выполняется в маленькой задаче FreeRTOS, а главный цикл в это время обслуживает веб-сервер.
// Если задачу создать не удалось, запрос выполняется напрямую (как раньше).
// ============================================================

void handleBootButton();
void servicePendingSelect();

constexpr uint32_t NET_TASK_STACK = 10240;
int netWaitDepth = 0;   // защита от повторного входа: обработчики веб-страниц сеть не используют

struct NetJob {
  HTTPClient* client;
  bool post;
  String postBody;
  String* outBody;        // куда положить тело ответа; nullptr — тело не читаем (его читает вызывающий код)
  int code;
  SemaphoreHandle_t done;
};

void netJobTask(void* arg) {
  NetJob* job = static_cast<NetJob*>(arg);
  job->code = job->post ? job->client->POST(job->postBody) : job->client->GET();
  if (job->outBody && job->code > 0) *job->outBody = job->client->getString();
  xSemaphoreGive(job->done);   // после этого задача к job больше не обращается
  vTaskDelete(nullptr);
}

int netRequestDirect(HTTPClient& client, bool post, const String& postBody, String* outBody) {
  int code = post ? client.POST(postBody) : client.GET();
  if (outBody && code > 0) *outBody = client.getString();
  return code;
}

// Возвращает HTTP-код (отрицательный — ошибка соединения).
int netRequest(HTTPClient& client, bool post, const String& postBody, String* outBody) {
  if (netWaitDepth == 0) server.handleClient();   // ответить браузеру до запроса
  SemaphoreHandle_t done = xSemaphoreCreateBinary();
  if (!done) return netRequestDirect(client, post, postBody, outBody);

  NetJob job{&client, post, postBody, outBody, -1, done};
  if (xTaskCreatePinnedToCore(netJobTask, "netjob", NET_TASK_STACK, &job, 1, nullptr, 0) != pdPASS) {
    vSemaphoreDelete(done);
    return netRequestDirect(client, post, postBody, outBody);
  }

  // Ждём завершения задачи, пока веб-сервер отвечает на запросы браузера.
  netWaitDepth++;
  while (xSemaphoreTake(done, pdMS_TO_TICKS(5)) != pdTRUE) {
    if (netWaitDepth == 1) {
      server.handleClient();
      handleBootButton();      // кнопка отвечает во время запроса
      servicePendingSelect();  // подтверждение «Случайный» / «Домашний» / «АВТО» не ждёт конца запроса
      if (clockMode) updateClock();  // часы продолжают идти, пока идёт запрос самолётов или погоды
    }
  }
  netWaitDepth--;
  vSemaphoreDelete(done);
  if (netWaitDepth == 0) server.handleClient();   // ответить браузеру сразу после запроса
  return job.code;
}

bool refreshToken() {
  lastOAuthHttpCode = 0;
  if (!apiConfigured()) {
    apiStatus = "не настроен"; lastApiError = "Введите Client ID и Client Secret на странице настроек";
    Serial.println("OpenSky API не настроен");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient https;

  if (!https.begin(client, TOKEN_URL)) {
    apiStatus = "ошибка соединения"; lastApiError = "Не удалось открыть адрес OAuth";
    Serial.println("Не удалось открыть OAuth URL");
    return false;
  }

  https.setTimeout(10000);
  https.addHeader("Content-Type", "application/x-www-form-urlencoded");

  String body =
    "grant_type=client_credentials&client_id=" +
    urlEncode(cfgOpenSkyClientId) +
    "&client_secret=" +
    urlEncode(cfgOpenSkyClientSecret);

  String response;
  int httpCode = netRequest(https, true, body, &response);
  lastOAuthHttpCode = httpCode;
  https.end();

  if (httpCode != 200) {
    apiStatus = "ошибка авторизации";
    if (httpCode == 400 || httpCode == 401 || httpCode == 403)
      lastApiError = "OpenSky OAuth HTTP " + String(httpCode) + ": проверьте Client ID и Client Secret";
    else
      lastApiError = "OpenSky OAuth HTTP " + String(httpCode);
    Serial.printf("OAuth HTTP error: %d\n", httpCode);
    Serial.println(response);
    return false;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, response);

  if (err) {
    Serial.print("Ошибка разбора OAuth JSON: ");
    Serial.println(err.c_str());
    return false;
  }

  String newToken = doc["access_token"] | "";

  if (newToken.length() == 0) {
    apiStatus = "ошибка авторизации"; lastApiError = "OAuth не вернул access_token";
    Serial.println("OAuth ответ не содержит access_token");
    return false;
  }

  accessToken = newToken;
  tokenReceivedAt = millis();

  apiStatus = "авторизация успешна"; lastApiError = "";
  Serial.println("OpenSky OAuth: токен получен");
  return true;
}

// ============================================================
// Запрос состояний самолётов
// ============================================================

bool fetchOpenSky(int range) {
  if (!cfgOpenSkyEnabled) return false;
  if (sourcePaused(srcOpenSky)) { sourceDiagSetError(0, "Пауза после предыдущей ошибки API"); return false; }
  srcOpenSky.nextAt = millis() + cfgOpenSkyIntervalMs;

  if (accessToken.length() == 0 ||
      millis() - tokenReceivedAt > TOKEN_REFRESH_MS) {
    if (!refreshToken()) {
      applyBackoff(srcOpenSky, lastOAuthHttpCode);
      return false;
    }
  }

  // Область запроса ограничена 200 км: больше — это сотни бортов (не хватает памяти разобрать ответ)
  // и 3–4 кредита за запрос (лимит 4000 в сутки, ошибка 429). Дальние борта дают ADS-B источники.
  int osRange = range > 200 ? 200 : range;
  double latDelta = (double)osRange / 111.0;
  double cosLat = cos(cfgCenterLat * 0.017453292519943295);
  if (cosLat < 0.1) cosLat = 0.1;
  double lonDelta = (double)osRange / (111.0 * cosLat);
  {
    // Стоимость запроса OpenSky зависит от площади (кв. градусы): до 25 — 1, до 100 — 2, до 400 — 3, больше — 4.
    double areaDeg2 = (2 * latDelta) * (2 * lonDelta);
    int cost = areaDeg2 <= 25 ? 1 : (areaDeg2 <= 100 ? 2 : (areaDeg2 <= 400 ? 3 : 4));
    srcOpenSky.nextAt = millis() + cfgOpenSkyIntervalMs * (unsigned long)cost;
  }

  String url = String(STATES_URL) +
    "?lamin=" + String(cfgCenterLat - latDelta, 5) +
    "&lomin=" + String(cfgCenterLon - lonDelta, 5) +
    "&lamax=" + String(cfgCenterLat + latDelta, 5) +
    "&lomax=" + String(cfgCenterLon + lonDelta, 5);

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient https;
  if (!https.begin(client, url)) { sourceDiagSetError(0, "Не удалось открыть соединение"); return false; }
  https.setTimeout(5000);
  https.addHeader("Authorization", "Bearer " + accessToken);
  String payload;
  int httpCode = netRequest(https, false, String(), &payload);
  sourceDiagSetHttpByTag('O', httpCode);

  if (httpCode == 401) {
    https.end();
    accessToken = "";
    if (!refreshToken()) {
      applyBackoff(srcOpenSky, lastOAuthHttpCode);
      return false;
    }
    if (!https.begin(client, url)) { sourceDiagSetError(0, "Не удалось повторно открыть соединение"); return false; }
    https.setTimeout(5000);
    https.addHeader("Authorization", "Bearer " + accessToken);
    httpCode = netRequest(https, false, String(), &payload);
    sourceDiagSetHttpByTag('O', httpCode);
  }

  if (httpCode != 200) {
    char diagnostic[64]; snprintf(diagnostic, sizeof(diagnostic), "HTTP %d", httpCode);
    sourceDiagSetError(0, diagnostic);
    Serial.printf("OpenSky HTTP error: %d\n", httpCode);
    https.end();
    applyBackoff(srcOpenSky, httpCode);
    return false;
  }

  https.end();

  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    Serial.println("Ошибка разбора states JSON");
    sourceDiagSetError(0, "Ошибка разбора JSON states");
    return false;
  }

  // У устройства нет часов: возраст позиции считаем от времени ответа сервера.
  unsigned long apiTime = doc["time"] | 0UL;
  if (apiTime == 0) { sourceDiagSetError(0, "В ответе нет времени данных"); return false; }

  int osTotal = 0, osAccepted = 0;
  JsonArray states = doc["states"].as<JsonArray>();
  if (!states.isNull()) {
    for (JsonVariant stateVariant : states) {
      JsonArray s = stateVariant.as<JsonArray>();
      osTotal++;
      sourceDiagSeen(0);
      if (s.isNull() || s.size() < 11) continue;
      // 0 icao24, 1 callsign, 3 time_position, 5 lon, 6 lat, 7 baro alt, 8 on_ground, 9 velocity, 10 track
      if (s[3].isNull() || s[5].isNull() || s[6].isNull()) continue;
      // Состояние на земле учитывается ниже по явному полю on_ground.

      double lon = s[5].as<double>();
      double lat = s[6].as<double>();
      double dist = distanceKm(cfgCenterLat, cfgCenterLon, lat, lon);
      if (dist > range) continue;

      double ageS = (double)apiTime - s[3].as<double>();
      if (ageS < 0) ageS = 0;
      if (ageS > MAX_POSITION_AGE_S) continue;

      const char* icaoSrc = s[0] | "";
      if (strlen(icaoSrc) != 6) continue;

      Aircraft c;
      c.source = 'O';
      c.onGroundKnown = !s[8].isNull();
      c.onGround = c.onGroundKnown && s[8].as<bool>();
      if (aircraftHiddenByGroundFilter(c)) continue;
      setIcao(c.icao, icaoSrc);
      setCallsign(c.callsign, s[1] | "");
      if (s.size() > 14) setSquawk(c.squawk, s[14] | "");   // OpenSky: индекс 14 — squawk
      c.lat = lat;
      c.lon = lon;
      c.altitudeM = s[7].isNull() ? -1 : s[7].as<double>();
      c.trackKnown = !s[10].isNull();
      c.track = c.trackKnown ? s[10].as<double>() : 0.0;
      c.speedMps = s[9].isNull() ? -1.0 : s[9].as<double>();   // нет данных — неизвестно, не 0
      c.verticalSpeedMps = (s.size() > 11 && !s[11].isNull()) ? s[11].as<double>() : NAN; // OpenSky: м/с
      c.distanceKm = dist;
      c.ageS = ageS;
      c.positionAt = positionAtFromAge(ageS);
      upsertAircraft(c);
      osAccepted++;
      sourceDiagAcceptedPosition(0, ageS);
    }
  }
  Serial.printf("OpenSky: states=%d, принято=%d, отброшено=%d\n", osTotal, osAccepted, osTotal - osAccepted);

  clearBackoff(srcOpenSky);
  return true;
}

// Один борт из ответа ADS-B (формат ADSBExchange v2). counters: [0] всего, [1] без ICAO, [2] нет позиции,
// [3] на земле, [4] старше MAX_POSITION_AGE_S, [5] вне радиуса, [6] принято.
void processAdsbAircraft(JsonObject a, int range, int* counters, char tag) {
  counters[0]++;
  sourceDiagSeen(sourceDiagIndexForTag(tag));

  const char* hexSrc = a["hex"] | "";
  if (strlen(hexSrc) != 6 || hexSrc[0] == '~') { counters[1]++; return; }   // '~' — не ICAO-адрес

  double lat = a["lat"] | (double)NAN;
  double lon = a["lon"] | (double)NAN;
  if (isnan(lat) || isnan(lon)) { counters[2]++; return; }

  // Не определяем on_ground по высоте или скорости: используем только поле API.

  double ageS = a["seen_pos"] | 9999.0;                      // секунды с последней позиции
  if (ageS > MAX_POSITION_AGE_S) { counters[4]++; return; }

  double dist = distanceKm(cfgCenterLat, cfgCenterLon, lat, lon);
  if (dist > range) { counters[5]++; return; }

  Aircraft c;
  c.source = tag;
  c.onGroundKnown = !a["on_ground"].isNull();
  c.onGround = c.onGroundKnown && a["on_ground"].as<bool>();
  if (aircraftHiddenByGroundFilter(c)) return;
  setIcao(c.icao, hexSrc);
  setCallsign(c.callsign, a["flight"] | "");
  setSquawk(c.squawk, a["squawk"] | "");
  setAircraftType(c.aircraftType, sizeof(c.aircraftType), a["t"] | "");
  c.lat = lat;
  c.lon = lon;
  double altFt = a["alt_baro"].is<const char*>() ? -1.0 : (a["alt_baro"] | -1.0);
  c.altitudeM = altFt >= 0 ? altFt * 0.3048 : -1;
  c.trackKnown = !a["track"].isNull();
  c.track = c.trackKnown ? a["track"].as<double>() : 0.0;
  c.speedMps = a["gs"].isNull() ? -1.0 : a["gs"].as<double>() * 0.514444;   // узлы → м/с; нет данных — -1
  double verticalRateFtMin = NAN;
  if (!a["baro_rate"].isNull()) verticalRateFtMin = a["baro_rate"].as<double>();
  else if (!a["geom_rate"].isNull()) verticalRateFtMin = a["geom_rate"].as<double>();
  c.verticalSpeedMps = isfinite(verticalRateFtMin) ? verticalRateFtMin * 0.00508 : NAN; // ft/min → м/с
  c.distanceKm = dist;
  c.ageS = ageS;
  c.positionAt = positionAtFromAge(ageS);
  upsertAircraft(c);
  counters[6]++;
  sourceDiagAcceptedPosition(sourceDiagIndexForTag(tag), ageS);
}

// Разбор одного ответа ADS-B источника потоком: ответ не загружается в память целиком,
// борта вырезаются по одному и разбираются маленьким JSON. Поэтому большие масштабы (до 926 км)
// не упираются в память ESP32-C3.
bool fetchAdsbTile(double lat0, double lon0, int radiusNm, int range, int* counters,
                   SourceState& st, char tag, const char* name, const char* urlFmt) {
  char url[160];
  snprintf(url, sizeof url, urlFmt, lat0, lon0, radiusNm);

  WiFiClientSecure secure;
  secure.setInsecure();
  WiFiClient plain;
  HTTPClient http;
  bool began = (strncmp(url, "https://", 8) == 0) ? http.begin(secure, url) : http.begin(plain, url);
  if (!began) { sourceDiagSetError(sourceDiagIndexForTag(tag), "Не удалось открыть соединение"); return false; }
  http.setTimeout(5000);
  http.setConnectTimeout(5000);
  // Некоторые серверы отклоняют запросы без понятного User-Agent (ответ 403).
  http.setUserAgent("Flight-Radar-D-Clock/1.1.05");
  http.addHeader("Accept", "application/json");
  if (tag == 'V') http.addHeader("X-Api-Key", cfgFlyItalyKey);
  // HTTP/1.0 нужен не всем: adsb.lol отвечает 426 (Upgrade Required) на HTTP/1.0 — для него используем HTTP/1.1.
  http.useHTTP10(tag != 'L' && tag != 'V');   // остальные источники — без chunked-кодирования, как раньше
  // Тело не читаем здесь: оно разбирается потоком ниже, в этом же потоке.
  int httpCode = netRequest(http, false, String(), nullptr);
  sourceDiagSetHttpByTag(tag, httpCode);

  if (httpCode != 200) {
    char diagnostic[64]; snprintf(diagnostic, sizeof(diagnostic), "HTTP %d", httpCode);
    sourceDiagSetError(sourceDiagIndexForTag(tag), diagnostic);
    Serial.printf("%s HTTP error: %d\n", name, httpCode);
    String errorBody = http.getString();
    if (errorBody.length() > 0) {
      if (errorBody[0] == '<') Serial.println("(HTML-страница вместо JSON — доступ закрыт сервисом)");
      else Serial.println(errorBody.substring(0, 200));
    }
    http.end();
    applyBackoff(st, httpCode);
    return false;
  }

  JsonDocument filter;
  filter["hex"] = true;
  filter["flight"] = true;
  filter["lat"] = true;
  filter["lon"] = true;
  filter["alt_baro"] = true;
  filter["track"] = true;
  filter["gs"] = true;
  filter["seen_pos"] = true;
  filter["baro_rate"] = true;
  filter["geom_rate"] = true;
  filter["squawk"] = true;
  filter["on_ground"] = true;
  filter["t"] = true; // ICAO type designator, если источник его передаёт

  const size_t OBJ_MAX = 2048;
  char* obj = (char*)malloc(OBJ_MAX);
  if (!obj) {
    Serial.printf("%s: нет памяти (heap=%u)\n", name, (unsigned)ESP.getFreeHeap());
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[256];
  bool inStr = false, esc = false, capturing = false, overflow = false, gotData = false;
  int depth = 0;
  size_t blen = 0;
  int bad = 0;
  bool aborted = false;
  unsigned long lastData = millis();

  while (millis() - lastData < 5000) {
    if (buttonEventPending()) { aborted = true; break; }   // нажата кнопка — бросаем запрос
    int avail = stream->available();
    if (avail <= 0) {
      if (!stream->connected()) break;
      server.handleClient();   // ждём данные и продолжаем отвечать браузеру
      handleBootButton();      // кнопка фиксируется во время чтения потока
      delay(2);
      continue;
    }
    int n = stream->read(buf, avail > (int)sizeof buf ? sizeof buf : avail);
    if (n <= 0) continue;
    lastData = millis();
    gotData = true;

    for (int i = 0; i < n; i++) {
      char ch = (char)buf[i];
      bool closedObject = false;
      if (inStr) {
        if (esc) esc = false;
        else if (ch == '\\') esc = true;
        else if (ch == '"') inStr = false;
      } else if (ch == '"') {
        inStr = true;
      } else if (ch == '{' || ch == '[') {
        depth++;
        // корень { = 1, массив ac [ = 2, борт { = 3
        if (ch == '{' && depth == 3) { capturing = true; overflow = false; blen = 0; }
      } else if (ch == '}' || ch == ']') {
        depth--;
        if (ch == '}' && depth == 2 && capturing) closedObject = true;
      }

      if (capturing) {
        if (blen < OBJ_MAX - 1) obj[blen++] = ch;
        else overflow = true;
      }

      if (closedObject) {
        capturing = false;
        if (!overflow) {
          obj[blen] = '\0';
          JsonDocument d;
          if (deserializeJson(d, (const char*)obj, DeserializationOption::Filter(filter)) == DeserializationError::Ok) {
            processAdsbAircraft(d.as<JsonObject>(), range, counters, tag);
          } else {
            bad++;
          }
        } else {
          bad++;
        }
      }
    }
  }

  free(obj);
  http.end();

  if (aborted) return false;
  if (!gotData) {
    Serial.printf("%s: пустой ответ\n", name);
    sourceDiagSetError(sourceDiagIndexForTag(tag), "Пустой ответ / тайм-аут");
    return false;
  }
  if (bad > 0) sourceDiagSetError(sourceDiagIndexForTag(tag), "Некоторые записи JSON не разобраны");
  if (bad > 0) Serial.printf("%s: пропущено борт(ов) с ошибкой разбора: %d\n", name, bad);
  return true;
}

// Источники в формате ADS-B (adsb.fi, airplanes.live) отдают борта в радиусе до 250 NM (463 км).
// Для большего радиуса область покрывается сеткой 3×3 с шагом ADSB_TILE_STEP_KM — борт учитывается один раз (по ICAO).
bool fetchAdsbSource(int range, SourceState& st, char tag, const char* name, const char* urlFmt, unsigned long intervalMs) {
  if (sourcePaused(st)) { sourceDiagSetError(sourceDiagIndexForTag(tag), "Пауза после предыдущей ошибки API"); return false; }

  bool tiled = range > ADSB_QUERY_MAX_KM;
  unsigned long gap = (intervalMs > ADSB_TILED_INTERVAL_MS) ? intervalMs : ADSB_TILED_INTERVAL_MS;
  st.nextAt = millis() + (tiled ? gap : intervalMs);

  int counters[7] = {0, 0, 0, 0, 0, 0, 0};
  bool anyOk = false;

  if (!tiled) {
    int radiusNm = (int)ceil(range / 1.852);
    if (radiusNm < 1) radiusNm = 1;
    anyOk = fetchAdsbTile(cfgCenterLat, cfgCenterLon, radiusNm, range, counters, st, tag, name, urlFmt);
  } else {
    int radiusNm = (int)ceil(ADSB_QUERY_MAX_KM / 1.852);
    const double steps[3] = {-(double)ADSB_TILE_STEP_KM, 0.0, (double)ADSB_TILE_STEP_KM};
    for (int iy = 0; iy < 3; iy++) {
      for (int ix = 0; ix < 3; ix++) {
        double tLat = cfgCenterLat + steps[iy] / 111.195;
        double tLon = cfgCenterLon + steps[ix] / (111.195 * cos(cfgCenterLat * 0.017453292519943295));
        if (buttonEventPending()) break;
        if (fetchAdsbTile(tLat, tLon, radiusNm, range, counters, st, tag, name, urlFmt)) anyOk = true;
        if (sourcePaused(st)) break;                          // 429 — дальше не запрашиваем
        // Публичный лимит: 1 запрос в секунду. Ждём, но кнопка прерывает ожидание.
        for (unsigned long w0 = millis(); millis() - w0 < 1100 && !buttonEventPending(); ) {
          server.handleClient();
          handleBootButton();
          delay(5);
        }
      }
      if (sourcePaused(st) || buttonEventPending()) break;
    }
  }

  if (buttonEventPending()) return false;   // неполная сетка не применяем: старые борта остаются
  if (!anyOk) return false;

  Serial.printf("%s: ac=%d, без ICAO=%d, нет позиции=%d, на земле=%d, старше %d с=%d, вне радиуса=%d, принято=%d\n",
                name, counters[0], counters[1], counters[2], counters[3], (int)MAX_POSITION_AGE_S,
                counters[4], counters[5], counters[6]);
  clearBackoff(st);
  return true;
}

// Flightradar24: официальный API (токен). bounds = север,юг,запад,восток.
bool fetchFr24(int range) {
  if (sourcePaused(srcFr24)) { sourceDiagSetError(5, "Пауза после предыдущей ошибки API"); return false; }
  srcFr24.nextAt = millis() + cfgFr24IntervalMs;
  if (cfgFr24Token.length() == 0) {
    Serial.println("Flightradar24: токен не задан");
    sourceDiagSetError(5, "API token не задан");
    return false;
  }

  int r = range > 300 ? 300 : range;   // большая область = много полётов = много кредитов и памяти
  double cosLat = cos(cfgCenterLat * 0.017453292519943295);
  if (fabs(cosLat) < 0.1) cosLat = 0.1;
  double north = cfgCenterLat + r / 111.195;
  double south = cfgCenterLat - r / 111.195;
  double dLon = r / (111.195 * cosLat);
  double west = cfgCenterLon - dLon;
  double east = cfgCenterLon + dLon;
  if (north > 90) north = 90;
  if (south < -90) south = -90;
  if (west < -180) west = -180;
  if (east > 180) east = 180;

  char url[200];
  snprintf(url, sizeof url,
           "https://fr24api.flightradar24.com/api/live/flight-positions/light?bounds=%.4f,%.4f,%.4f,%.4f",
           north, south, west, east);

  WiFiClientSecure secure;
  secure.setInsecure();
  HTTPClient http;
  if (!http.begin(secure, url)) { sourceDiagSetError(5, "Не удалось открыть соединение"); return false; }
  http.setTimeout(5000);
  http.setUserAgent("Flight-Radar-D-Clock/1.1.05");
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Version", "v1");
  http.addHeader("Authorization", String("Bearer ") + cfgFr24Token);
  String payload;
  int httpCode = netRequest(http, false, String(), &payload);
  sourceDiagSetHttpByTag('F', httpCode);

  if (httpCode != 200) {
    char diagnostic[64]; snprintf(diagnostic, sizeof(diagnostic), "HTTP %d", httpCode);
    sourceDiagSetError(5, diagnostic);
    Serial.printf("Flightradar24 HTTP error: %d\n", httpCode);
    if (payload.length() > 0) Serial.println(payload.substring(0, 200));
    http.end();
    applyBackoff(srcFr24, httpCode);
    return false;
  }

  http.end();

  JsonDocument filter;
  filter["data"][0]["hex"] = true;
  filter["data"][0]["callsign"] = true;
  filter["data"][0]["lat"] = true;
  filter["data"][0]["lon"] = true;
  filter["data"][0]["track"] = true;
  filter["data"][0]["alt"] = true;
  filter["data"][0]["gspeed"] = true;
  filter["data"][0]["vspeed"] = true;
  filter["data"][0]["squawk"] = true;
  filter["data"][0]["aircraft_type"] = true;
  filter["data"][0]["aircraft_code"] = true;
  filter["data"][0]["type"] = true;

  JsonDocument doc;
  if (deserializeJson(doc, payload, DeserializationOption::Filter(filter))) {
    Serial.println("Ошибка разбора JSON: Flightradar24");
    sourceDiagSetError(5, "Ошибка разбора JSON");
    return false;
  }

  int total = 0, accepted = 0;
  JsonArray arr = doc["data"].as<JsonArray>();
  if (!arr.isNull()) {
    for (JsonVariant v : arr) {
      JsonObject a = v.as<JsonObject>();
      if (a.isNull()) continue;
      total++;
      sourceDiagSeen(5);

      const char* hexSrc = a["hex"] | "";
      if (strlen(hexSrc) != 6) continue;
      double lat = a["lat"] | (double)NAN;
      double lon = a["lon"] | (double)NAN;
      if (isnan(lat) || isnan(lon)) continue;
      double altFt = a["alt"] | 0.0;
      if (altFt <= 0) continue;                                   // на земле
      double dist = distanceKm(cfgCenterLat, cfgCenterLon, lat, lon);
      if (dist > range) continue;

      Aircraft c;
      c.source = 'F';
      setIcao(c.icao, hexSrc);
      setCallsign(c.callsign, a["callsign"] | "");
      setSquawk(c.squawk, a["squawk"] | "");
      const char* frType = a["aircraft_type"] | "";
      if (!frType[0]) frType = a["aircraft_code"] | "";
      if (!frType[0]) frType = a["type"] | "";
      setAircraftType(c.aircraftType, sizeof(c.aircraftType), frType);
      c.lat = lat;
      c.lon = lon;
      c.altitudeM = altFt * 0.3048;
      c.trackKnown = !a["track"].isNull();
  c.track = c.trackKnown ? a["track"].as<double>() : 0.0;
      c.speedMps = a["gspeed"].isNull() ? -1.0 : a["gspeed"].as<double>() * 0.514444;   // узлы → м/с; нет данных — -1
      double fr24VerticalFtMin = a["vspeed"] | (double)NAN;
      c.verticalSpeedMps = isfinite(fr24VerticalFtMin) ? fr24VerticalFtMin * 0.00508 : NAN; // если API передал ft/min
      c.distanceKm = dist;
      c.ageS = 0;                                                 // возраст позиции в ответе не приходит
      c.positionAt = millis();
      upsertAircraft(c);
      accepted++;
      sourceDiagAcceptedPosition(5, NAN); // API не отдаёт возраст позиции
    }
  }
  Serial.printf("Flightradar24: всего=%d, принято=%d\n", total, accepted);
  clearBackoff(srcFr24);
  return true;
}

// FR24 Standard API: локальный сервер в сети, без токена. Радиус серверу передаётся в морских милях.
// Высота (altitude_ft) и скорость (speed_kt) приходят из ветки сервера esp32-altitude-speed.
// Внутренний fr24_id — не ICAO: если поля hex нет, самолёт хранится по fr24Id с пустым ICAO.
bool fetchFr24StandardSingle(int range, const String& host, int port) {
  // Жёсткий минимум: даже при ошибочном значении в настройках запрос не чаще FR24_STANDARD_MIN_INTERVAL_MS.
  auto scheduleNext = [&]() { srcFr24s.nextAt = millis() + max(cfgFr24sIntervalMs, FR24_STANDARD_MIN_INTERVAL_MS); };
  if (host.length() == 0) { sourceDiagSetError(7, "Адрес сервера не задан"); scheduleNext(); return false; }

  int distNm = (int)lround(range / 1.852);
  if (distNm < 1) distNm = 1;
  if (distNm > FR24_STANDARD_MAX_NM) distNm = FR24_STANDARD_MAX_NM;   // не дальше 500 NM (926 км)
  char url[220];
  snprintf(url, sizeof url, "http://%s:%d/v2/lat/%.5f/lon/%.5f/dist/%d",
           host.c_str(), port, cfgCenterLat, cfgCenterLon, distNm);

  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, url)) { sourceDiagSetError(7, "Не удалось открыть соединение"); scheduleNext(); return false; }
  http.setTimeout(7000);
  http.setUserAgent("Flight-Radar-D-Clock/1.1.182");
  http.addHeader("Accept", "application/json");

  // GET выполняется в netJobTask, но чтение потока — только здесь, одной задачей.
  // Важно: не передаём String* в netRequest, поэтому весь JSON не копируется в RAM.
  const int httpCode = netRequest(http, false, String(), nullptr);
  const int responseLength = http.getSize();
  sourceDiagSetHttpByTag('S', httpCode);
  if (httpCode != 200) {
    char diagnostic[64]; snprintf(diagnostic, sizeof(diagnostic), "HTTP %d", httpCode);
    sourceDiagSetError(7, diagnostic);
    Serial.printf("FR24 Standard API HTTP error: %d\n", httpCode);
    http.end();
    applyBackoff(srcFr24s, httpCode);
    scheduleNext();
    return false;
  }

  if (responseLength > 98304) {
    Serial.printf("[FR24] Ответ слишком большой: Content-Length=%d\n", responseLength);
    http.end();
    sourceDiagSetError(7, "Ответ API превышает лимит 96 КБ");
    applyBackoff(srcFr24s, -1); scheduleNext();
    return false;
  }
  if (ESP.getFreeHeap() < 9000) {
    http.end();
    sourceDiagSetError(7, "Недостаточно свободной памяти для разбора");
    scheduleNext();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  if (!stream) {
    http.end();
    sourceDiagSetError(7, "HTTP 200: поток недоступен");
    applyBackoff(srcFr24s, -1); scheduleNext();
    return false;
  }

  const uint32_t startedAt = millis();
  uint32_t lastByteAt = startedAt;
  auto readByte = [&](char& out) -> bool {
    while (millis() - lastByteAt < 7000 && millis() - startedAt < 25000) {
      if (stream->available() > 0) {
        int ch = stream->read();
        if (ch >= 0) { out = (char)ch; lastByteAt = millis(); return true; }
      }
      if (!stream->connected() && stream->available() == 0) return false;
      server.handleClient();   // веб-страница и кнопка отвечают во время чтения потока
      handleBootButton();
      vTaskDelay(1);
    }
    return false;
  };

  // Серверный JSON начинается с {"ac":[...]. Ищем начало массива,
  // ограничивая поиск, чтобы не принять повреждённый/чужой ответ.
  bool foundArray = false;
  char prev = 0, ch = 0;
  int scanned = 0;
  while (scanned++ < 1024 && readByte(ch)) {
    if (prev == '"' && ch == 'a') {
      char c1, c2, c3;
      if (readByte(c1) && readByte(c2) && readByte(c3) && c1 == 'c' && c2 == '"') {
        char c = c3;
        while (c == ' ' || c == '\r' || c == '\n' || c == '\t') if (!readByte(c)) break;
        if (c == ':') {
          if (!readByte(c)) break;
          while (c == ' ' || c == '\r' || c == '\n' || c == '\t') if (!readByte(c)) break;
          if (c == '[') { foundArray = true; break; }
        }
      }
    }
    prev = ch;
  }
  if (!foundArray) {
    Serial.printf("[FR24] Не найден массив ac; Content-Length=%d; heap=%u\n", responseLength, (unsigned)ESP.getFreeHeap());
    http.end();
    sourceDiagSetError(7, "Некорректный JSON: нет массива ac");
    applyBackoff(srcFr24s, -1); scheduleNext();
    return false;
  }

  JsonDocument filter;
  const char* keys[] = {"fr24_id","hex","icao","icao24","icao_hex","lat","lon","seen","seen_pos",
    "callsign","flight","flight_number","flightNumber","track","on_ground","altitude_ft","speed_kt","aircraft_type","airline_name",
    "origin_name","origin","destination_name","destination","flight","status","status_text"};
  for (const char* key : keys) filter[key] = true;

  // Буфер содержит только один объект самолёта. Весь ответ API в String/JsonDocument не загружается.
  // Промежуточный список ограничен текущим лимитом памяти; в merged он попадёт
  // только после проверки закрытия массива и корневого JSON-объекта.
  // Запись борта с названиями авиакомпании/аэропортов весит ~1,5–3 КБ, поэтому буфер 4 КБ в куче (не на стеке).
  static constexpr size_t FR24_OBJECT_BUFFER = 4096;
  char* objectBuffer = static_cast<char*>(malloc(FR24_OBJECT_BUFFER));
  if (!objectBuffer) {
    http.end(); sourceDiagSetError(7, "Недостаточно памяти для буфера объекта");
    scheduleNext(); return false;
  }
  const int stageCapacity = min(48, aircraftLimitByHeap());
  Aircraft* staged = static_cast<Aircraft*>(malloc(sizeof(Aircraft) * stageCapacity));
  if (!staged) {
    free(objectBuffer);
    http.end(); sourceDiagSetError(7, "Недостаточно памяти для временного списка");
    scheduleNext(); return false;
  }
  int stagedCount = 0;
  int total = 0, accepted = 0;
  bool arrayEnded = false, parseFailed = false;
  int oversized = 0;
  const unsigned long nowMs = millis();
  int rejAge = 0, rejDist = 0, rejGround = 0, rejSpeed = 0, noIcao = 0;

  while (!arrayEnded) {
    if (!readByte(ch)) { parseFailed = true; break; }
    if (ch == ' ' || ch == '\r' || ch == '\n' || ch == '\t' || ch == ',') continue;
    if (ch == ']') { arrayEnded = true; break; }
    if (ch != '{') { parseFailed = true; break; }

    size_t used = 0;
    int depth = 0;
    bool inString = false, escaped = false, objectComplete = false, overflow = false;
    do {
      // Слишком длинный объект пропускаем целиком (дочитываем до его конца), остальные борта не теряются.
      if (!overflow) {
        if (used + 1 >= FR24_OBJECT_BUFFER) overflow = true;
        else objectBuffer[used++] = ch;
      }
      if (inString) {
        if (escaped) escaped = false;
        else if (ch == '\\') escaped = true;
        else if (ch == '"') inString = false;
      } else {
        if (ch == '"') inString = true;
        else if (ch == '{') depth++;
        else if (ch == '}') {
          depth--;
          if (depth == 0) objectComplete = true;
        }
      }
      if (objectComplete) break;
      if (!readByte(ch)) { parseFailed = true; break; }
    } while (true);
    if (parseFailed || !objectComplete) { parseFailed = true; break; }
    if (overflow) {
      total++; oversized++;
      Serial.printf("[FR24] Объект #%d длиннее %u байт — пропущен\n", total, (unsigned)FR24_OBJECT_BUFFER);
      continue;
    }
    objectBuffer[used] = '\0';
    total++;
    sourceDiagSeen(7);

    JsonDocument doc;
    DeserializationError jsonError = deserializeJson(doc, objectBuffer, DeserializationOption::Filter(filter));
    if (jsonError) { parseFailed = true; Serial.printf("[FR24] Ошибка объекта #%d: %s\n", total, jsonError.c_str()); break; }
    JsonObject a = doc.as<JsonObject>();
    const char* idSrc = a["fr24_id"] | "";
    if (!idSrc[0]) continue;
    double lat = a["lat"] | (double)NAN;
    double lon = a["lon"] | (double)NAN;
    if (!isfinite(lat) || !isfinite(lon) || lat < -90 || lat > 90 || lon < -180 || lon > 180) continue;
    double ageS = a["seen_pos"] | (double)NAN;
    if (!isfinite(ageS)) ageS = a["seen"] | (double)NAN;
    if (!isfinite(ageS) || ageS < 0 || ageS > MAX_POSITION_AGE_S) { rejAge++; continue; }
    double dist = distanceKm(cfgCenterLat, cfgCenterLon, lat, lon);
    if (dist > range) { rejDist++; continue; }

    Aircraft c;
    c.source = 'S';
    c.onGroundKnown = !a["on_ground"].isNull();
    c.onGround = c.onGroundKnown && a["on_ground"].as<bool>();
    if (aircraftHiddenByGroundFilter(c)) {
      if (cfgHideGroundAircraft && c.onGroundKnown && c.onGround) rejGround++; else rejSpeed++;
      continue;
    }
    const char* hexSrc = a["hex"] | "";
    if (!hexSrc[0]) hexSrc = a["icao"] | "";
    if (!hexSrc[0]) hexSrc = a["icao24"] | "";
    if (!hexSrc[0]) hexSrc = a["icao_hex"] | "";
    bool hexOk = strlen(hexSrc) == 6;
    for (int k = 0; hexOk && k < 6; k++) hexOk = isxdigit((unsigned char)hexSrc[k]) != 0;
    if (hexOk) setIcao(c.icao, hexSrc); else { c.icao[0] = '\0'; noIcao++; }
    strncpy(c.fr24Id, idSrc, sizeof(c.fr24Id) - 1);
    c.fr24Id[sizeof(c.fr24Id) - 1] = '\0';
    const char* callsign = a["callsign"] | "";
    if (!callsign[0]) callsign = a["flight"] | "";
    setCallsign(c.callsign, callsign);
    // Поле flight в FR24 Standard API — это позывной (callsign), не коммерческий номер рейса.
    // Не копируем его в flightNumber, иначе на экране две одинаковые строки.
    copyTextField(c.flightNumber, sizeof(c.flightNumber), a["flight_number"] | "");
    if (!c.flightNumber[0]) copyTextField(c.flightNumber, sizeof(c.flightNumber), a["flightNumber"] | "");
    setAircraftType(c.aircraftType, sizeof(c.aircraftType), a["aircraft_type"] | "");
    copyTextField(c.airlineName, sizeof(c.airlineName), a["airline_name"] | "");
    copyTextField(c.originName, sizeof(c.originName), a["origin_name"] | "");
    copyTextField(c.destinationName, sizeof(c.destinationName), a["destination_name"] | "");
    copyTextField(c.originCode, sizeof(c.originCode), a["origin"] | "");
    copyTextField(c.destinationCode, sizeof(c.destinationCode), a["destination"] | "");
    const char* flightStatus = a["status"] | "";
    if (!flightStatus[0]) flightStatus = a["status_text"] | "";
    copyTextField(c.flightStatus, sizeof(c.flightStatus), flightStatus);
    c.lat = lat;
    c.lon = lon;
    const double altitudeFt = a["altitude_ft"] | (double)NAN;
    const double speedKt = a["speed_kt"] | (double)NAN;
    c.altitudeM = (isfinite(altitudeFt) && altitudeFt >= 0.0) ? altitudeFt * 0.3048 : -1.0;
    c.speedMps = (isfinite(speedKt) && speedKt >= 0.0) ? speedKt * 0.514444 : -1.0;
    c.verticalSpeedMps = NAN;
    double trk = a["track"] | (double)NAN;
    c.trackKnown = isfinite(trk);
    c.track = c.trackKnown ? trk : 0.0;
    c.distanceKm = dist;
    c.ageS = ageS;
    const unsigned long ageMs = (unsigned long)(ageS * 1000.0);
    // Возраст считаем от момента разбора этого объекта, а не от начала потока (поток может идти долго).
    const unsigned long receivedMs = millis();
    c.positionAt = receivedMs > ageMs ? receivedMs - ageMs : 0;
    // Дедупликация внутри временного списка; глобальный merged пока не меняем.
    int duplicate = -1;
    for (int si = 0; si < stagedCount; ++si) {
      if (sameAircraftKey(staged[si], c)) { duplicate = si; break; }
    }
    if (duplicate >= 0) {
      if (c.ageS < staged[duplicate].ageS) staged[duplicate] = c;
    } else if (stagedCount < stageCapacity) {
      staged[stagedCount++] = c;
    } else {
      int worst = -1;
      for (int si = 0; si < stagedCount; ++si) {
        if (aircraftIsSelected(staged[si])) continue;
        if (worst < 0 || staged[si].ageS > staged[worst].ageS ||
            (staged[si].ageS == staged[worst].ageS && staged[si].distanceKm > staged[worst].distanceKm)) worst = si;
      }
      if (worst >= 0 && (aircraftIsSelected(c) || c.ageS < staged[worst].ageS ||
          (c.ageS == staged[worst].ageS && c.distanceKm < staged[worst].distanceKm))) staged[worst] = c;
    }
    accepted++;
    sourceDiagAcceptedPosition(7, ageS);
  }

  // Убеждаемся, что тело не оборвалось сразу после массива.
  bool rootClosed = false;
  if (arrayEnded) {
    while (readByte(ch)) {
      if (ch == '}') { rootClosed = true; break; }
    }
  }
  http.end();
  free(objectBuffer);
  if (parseFailed || !arrayEnded || !rootClosed) {
    free(staged);
    Serial.printf("[FR24] Поток JSON повреждён/оборван: total=%d accepted=%d Content-Length=%d heap=%u\n",
                  total, accepted, responseLength, (unsigned)ESP.getFreeHeap());
    sourceDiagSetError(7, "Поток JSON оборван или повреждён");
    applyBackoff(srcFr24s, -1); scheduleNext();
    return false;
  }
  // Транзакционная фиксация: только теперь записи попадают в общий список.
  for (int si = 0; si < stagedCount; ++si) upsertAircraft(staged[si]);
  free(staged);
  Serial.printf("[FR24] Потоковый разбор OK: объектов=%d, принято=%d, staged=%d, пропущено длинных=%d, Content-Length=%d, heap=%u\n",
                total, accepted, stagedCount, oversized, responseLength, (unsigned)ESP.getFreeHeap());
  Serial.printf("[FR24] чтение потока: %lu мс, объектов=%d, принято=%d, отброшено: возраст=%d, дистанция=%d, на земле=%d, скорость=%d; без ICAO=%d\n",
                (unsigned long)(millis() - nowMs), total, accepted, rejAge, rejDist, rejGround, rejSpeed, noIcao);
  clearBackoff(srcFr24s);
  scheduleNext();
  return true;
}


bool fetchFr24Standard(int range) {
  if (!cfgFr24sEnabled) return false;
  struct Endpoint { bool enabled; const String* host; int port; const char* label; };
  const Endpoint endpoints[] = {
    {cfgFr24sPrimaryEnabled, &cfgFr24sHost, cfgFr24sPort, "основной"},
    {cfgFr24sEnabled2, &cfgFr24sHost2, cfgFr24sPort2, "альтернативный 1"},
    {cfgFr24sEnabled3, &cfgFr24sHost3, cfgFr24sPort3, "альтернативный 2"}
  };
  bool anyEnabled = false;
  for (const auto& ep : endpoints) if (ep.enabled && ep.host->length() > 0) anyEnabled = true;
  if (!anyEnabled) {
    srcFr24s.nextAt = millis() + max(cfgFr24sIntervalMs, FR24_STANDARD_MIN_INTERVAL_MS);
    sourceDiagSetError(7, "Все адреса FR24 Standard API отключены");
    return false;
  }
  for (const auto& ep : endpoints) {
    if (!ep.enabled || ep.host->length() == 0) continue;
    Serial.printf("[FR24] Проверка %s сервера %s:%d\n", ep.label, ep.host->c_str(), ep.port);
    if (fetchFr24StandardSingle(range, *ep.host, ep.port)) {
      Serial.printf("[FR24] Используется %s сервер %s:%d\n", ep.label, ep.host->c_str(), ep.port);
      return true;
    }
    Serial.printf("[FR24] Сервер %s:%d не ответил корректными данными, пробуем следующий\n", ep.host->c_str(), ep.port);
  }
  srcFr24s.nextAt = millis() + max(cfgFr24sIntervalMs, FR24_STANDARD_MIN_INTERVAL_MS);
  return false;
}

// FlyItalyADSB: один запрос на радиус (бесплатный план — до 500 км), без сетки.
bool fetchFlyItaly(int range) {
  if (sourcePaused(srcFlyItaly)) { sourceDiagSetError(6, "Пауза после предыдущей ошибки API"); return false; }
  srcFlyItaly.nextAt = millis() + FLYITALY_INTERVAL_MS;
  if (cfgFlyItalyKey.length() == 0) {
    sourceDiagSetError(6, "API-ключ не задан");
    return false;
  }
  const int r = range > FLYITALY_MAX_KM ? FLYITALY_MAX_KM : range;
  int counters[7] = {0, 0, 0, 0, 0, 0, 0};
  if (!fetchAdsbTile(cfgCenterLat, cfgCenterLon, r, r, counters, srcFlyItaly, 'V', "FlyItalyADSB",
                     "https://api.flyitalyadsb.com/v2/lat/%.5f/lon/%.5f/dist/%d")) return false;
  Serial.printf("FlyItalyADSB: ac=%d, принято=%d\n", counters[0], counters[6]);
  clearBackoff(srcFlyItaly);
  return true;
}

// fr24-rest-Test: независимый источник FR24 REST. Работает по той же схеме,
// что и остальные провайдеры: проверка координат/радиуса/свежести и upsertAircraft().
bool fetchFr24RestTest(int range) {
  if (!cfgFr24RestTestEnabled || millis() < srcFr24RestTest.nextAt) return false;
  srcFr24RestTest.nextAt = millis() + cfgFr24RestTestIntervalMs;
  fr24RestTestStats.lastAttemptAt = millis();
  fr24RestTestStats.httpCode = 0;
  fr24RestTestStats.received = fr24RestTestStats.validPositions = 0;
  fr24RestTestStats.withHeading = fr24RestTestStats.withAltitude = fr24RestTestStats.withSpeed = 0;
  fr24RestTestStats.withRegistration = fr24RestTestStats.withCallsign = 0;
  fr24RestTestStats.withAircraftModel = fr24RestTestStats.withOrigin = 0;
  fr24RestTestStats.withDestination = fr24RestTestStats.withFlightNumber = fr24RestTestStats.withRadar = 0;
  fr24RestTestStats.lastError[0] = '\0';

  char url[256];
  snprintf(url, sizeof(url), "https://fr24-rest.vercel.app/api/nearby?lat=%.5f&lon=%.5f&radius=%d",
           cfgCenterLat, cfgCenterLon, range);
  WiFiClientSecure secure;
  secure.setInsecure();
  HTTPClient http;
  if (!http.begin(secure, url)) {
    fr24RestTestStats.lastResult = 0;
    snprintf(fr24RestTestStats.lastError, sizeof(fr24RestTestStats.lastError), "Не удалось открыть HTTPS соединение");
    Serial.println("fr24-rest-Test: не удалось открыть HTTPS соединение");
    return false;
  }
  http.setTimeout(8000);
  http.setConnectTimeout(6000);
  http.setUserAgent("Flight-Radar-D-Clock/1.1.129");
  http.addHeader("Accept", "application/json");
  String payload;
  int httpCode = netRequest(http, false, String(), &payload);
  fr24RestTestStats.httpCode = httpCode;
  if (httpCode != 200) {
    snprintf(fr24RestTestStats.lastError, sizeof(fr24RestTestStats.lastError), "HTTP %d", httpCode);
    fr24RestTestStats.lastResult = 0;
    http.end();
    Serial.printf("fr24-rest-Test HTTP error: %d\n", httpCode);
    return false;
  }
  http.end();

  // Поддерживаем текущую схему data[] и совместимые варианты обёртки ответа.
  // Фильтр содержит все используемые поля, чтобы не раздувать расход RAM на ESP32.
  JsonDocument filter;
  filter["success"] = true;
  filter["count"] = true;
  const char* keys[] = {"id","hex","icao","icao24","latitude","longitude","lat","lon",
    "heading","track","altitude","speed","registration","callsign","flight","flightNumber",
    "radar","model","aircraft_type","aircraft_code","type","t","originCode","destinationCode","timestamp","seen","age","squawk","on_ground"};
  for (const char* key : keys) { filter["data"][0][key] = true; filter["aircraft"][0][key] = true; filter["flights"][0][key] = true; }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter));
  JsonVariant arrValue = doc["data"];
  if (!arrValue.is<JsonArray>()) arrValue = doc["aircraft"];
  if (!arrValue.is<JsonArray>()) arrValue = doc["flights"];
  JsonArray arr = arrValue.as<JsonArray>();
  if (err || arr.isNull()) {
    fr24RestTestStats.lastResult = 0;
    snprintf(fr24RestTestStats.lastError, sizeof(fr24RestTestStats.lastError), "JSON/schema: нет массива data/aircraft/flights");
    Serial.printf("fr24-rest-Test: invalid JSON/schema, HTTP=%d, body=%s\n", httpCode, payload.substring(0, 180).c_str());
    return false;
  }
  if (!doc["success"].isNull() && doc["success"] != true) {
    fr24RestTestStats.lastResult = 0;
    snprintf(fr24RestTestStats.lastError, sizeof(fr24RestTestStats.lastError), "API success=false");
    Serial.printf("fr24-rest-Test: API success=false, body=%s\n", payload.substring(0, 180).c_str());
    return false;
  }

  fr24RestTestStats.received = doc["count"] | (int)arr.size();
  int accepted = 0, noPosition = 0, outOfRange = 0, stale = 0;
  const unsigned long nowMs = millis();
  for (JsonVariant v : arr) {
    JsonObject a = v.as<JsonObject>();
    if (a.isNull()) continue;
    const char* latKey = !a["latitude"].isNull() ? "latitude" : "lat";
    const char* lonKey = !a["longitude"].isNull() ? "longitude" : "lon";
    double lat = a[latKey] | (double)NAN;
    double lon = a[lonKey] | (double)NAN;
    if (!isfinite(lat) || !isfinite(lon) || lat < -90 || lat > 90 || lon < -180 || lon > 180) { noPosition++; continue; }
    fr24RestTestStats.validPositions++;
    double dist = distanceKm(cfgCenterLat, cfgCenterLon, lat, lon);
    if (dist > range) { outOfRange++; continue; }

    double ageS = !a["age"].isNull() ? a["age"].as<double>() :
                  (!a["seen"].isNull() ? a["seen"].as<double>() : 0.0);
    if (!isfinite(ageS) || ageS < 0) ageS = 0;
    if (ageS > MAX_POSITION_AGE_S) { stale++; continue; }

    Aircraft c;
    c.source = 'T';
    c.onGroundKnown = !a["on_ground"].isNull();
    c.onGround = c.onGroundKnown && a["on_ground"].as<bool>();
    if (aircraftHiddenByGroundFilter(c)) continue;
    const char* id = a["id"] | "";
    const char* hex = !a["hex"].isNull() ? a["hex"].as<const char*>() :
                      (!a["icao"].isNull() ? a["icao"].as<const char*>() :
                       (!a["icao24"].isNull() ? a["icao24"].as<const char*>() : ""));
    bool hexOk = strlen(hex) == 6;
    for (int k = 0; hexOk && k < 6; k++) hexOk = isxdigit((unsigned char)hex[k]) != 0;
    if (hexOk) setIcao(c.icao, hex); else c.icao[0] = '\0';
    if (id[0] != '\0') {
      strncpy(c.fr24Id, id, sizeof(c.fr24Id) - 1);
      c.fr24Id[sizeof(c.fr24Id) - 1] = '\0';
    } else if (!hexOk) {
      // Если API не прислал ни ICAO, ни ID, не создаём нестабильную запись.
      noPosition++;
      continue;
    }
    const char* call = !a["callsign"].isNull() ? a["callsign"].as<const char*>() :
                       (!a["flight"].isNull() ? a["flight"].as<const char*>() :
                        (!a["registration"].isNull() ? a["registration"].as<const char*>() : ""));
    setCallsign(c.callsign, call);
    copyTextField(c.flightNumber, sizeof(c.flightNumber), a["flightNumber"] | "");
    copyTextField(c.originCode, sizeof(c.originCode), a["originCode"] | "");
    copyTextField(c.destinationCode, sizeof(c.destinationCode), a["destinationCode"] | "");
    setSquawk(c.squawk, a["squawk"] | "");
    const char* testType = a["aircraft_type"] | "";
    if (!testType[0]) testType = a["aircraft_code"] | "";
    if (!testType[0]) testType = a["type"] | "";
    if (!testType[0]) testType = a["t"] | "";
    if (!testType[0]) testType = a["model"] | "";
    setAircraftType(c.aircraftType, sizeof(c.aircraftType), testType);
    c.lat = lat; c.lon = lon;
    // FR24 обычно передаёт altitude в ft и speed в knots; в модели прибора используются m и m/s.
    double alt = a["altitude"] | (double)NAN;
    c.altitudeM = isfinite(alt) && alt >= 0 ? alt * 0.3048 : -1;
    double spd = a["speed"] | (double)NAN;
    c.speedMps = isfinite(spd) && spd >= 0 ? spd * 0.514444 : -1;
    double hdg = !a["heading"].isNull() ? a["heading"].as<double>() :
                 (!a["track"].isNull() ? a["track"].as<double>() : (double)NAN);
    c.trackKnown = isfinite(hdg);
    c.track = c.trackKnown ? fmod(hdg + 360.0, 360.0) : 0.0;
    c.verticalSpeedMps = NAN;
    c.distanceKm = dist; c.ageS = ageS;
    const unsigned long ageMs = (unsigned long)(ageS * 1000.0);
    c.positionAt = nowMs > ageMs ? nowMs - ageMs : 0;
    upsertAircraft(c);
    accepted++;
    if (!a["heading"].isNull() || !a["track"].isNull()) fr24RestTestStats.withHeading++;
    if (!a["altitude"].isNull()) fr24RestTestStats.withAltitude++;
    if (!a["speed"].isNull()) fr24RestTestStats.withSpeed++;
    if (!a["registration"].isNull()) fr24RestTestStats.withRegistration++;
    if (!a["callsign"].isNull()) fr24RestTestStats.withCallsign++;
    if (!a["model"].isNull()) fr24RestTestStats.withAircraftModel++;
    if (!a["originCode"].isNull()) fr24RestTestStats.withOrigin++;
    if (!a["destinationCode"].isNull()) fr24RestTestStats.withDestination++;
    if (!a["flightNumber"].isNull()) fr24RestTestStats.withFlightNumber++;
    if (!a["radar"].isNull()) fr24RestTestStats.withRadar++;
  }
  fr24RestTestStats.lastResult = 1;
  fr24RestTestStats.lastSuccessAt = nowMs;
  if (accepted == 0) snprintf(fr24RestTestStats.lastError, sizeof(fr24RestTestStats.lastError), "Нет бортов в радиусе %d км (без позиции=%d, вне=%d, старые=%d)", range, noPosition, outOfRange, stale);
  Serial.printf("fr24-rest-Test: получено=%d, координаты=%d, принято=%d, вне=%d, старые=%d\n",
                fr24RestTestStats.received, fr24RestTestStats.validPositions, accepted, outOfRange, stale);
  return true;
}

// FR24 Live Feed «ведёт один», пока отвечает вовремя: ответ не старше интервала + 10 с.
// После включения (или загрузки) до первого ответа ему даётся 15 с.
constexpr unsigned long FR24_WEB_FAILOVER_MS = 10000UL;
constexpr unsigned long FR24_WEB_STARTUP_MS = 15000UL;
static unsigned long fr24WebLastOkAt = 0;
static unsigned long fr24WebWatchSince = 0;

bool fr24WebHealthy() {
  if (!cfgFr24WebEnabled) return false;
  const unsigned long now = millis();
  if (fr24WebLastOkAt != 0) return (now - fr24WebLastOkAt) <= (cfgFr24WebIntervalMs + FR24_WEB_FAILOVER_MS);
  return fr24WebWatchSince != 0 && (now - fr24WebWatchSince) <= FR24_WEB_STARTUP_MS;
}

// Запрос FR24 Live Feed идёт в отдельной задаче, а loop() на это время обслуживает веб, кнопку и часы
// (как netRequest() у остальных источников): TLS-рукопожатие и чтение ответа больше не замораживают интерфейс.
struct Fr24WebJob {
  float north, south, west, east;
  fr24::WebFeedResult* result;
  std::string* error;
  bool ok;
  SemaphoreHandle_t done;
};

static void fr24WebTask(void* arg) {
  Fr24WebJob* job = static_cast<Fr24WebJob*>(arg);
  job->ok = fr24::fetch_web_live_feed(job->north, job->south, job->west, job->east, 50, 200,
                                      *job->result, *job->error);
  xSemaphoreGive(job->done);   // после этого задача к job больше не обращается
  vTaskDelete(nullptr);
}

bool fr24WebFetchServiced(float north, float south, float west, float east,
                          fr24::WebFeedResult& result, std::string& error) {
  Fr24WebJob job{north, south, west, east, &result, &error, false, nullptr};
  job.done = xSemaphoreCreateBinary();
  if (job.done && xTaskCreatePinnedToCore(fr24WebTask, "fr24web", NET_TASK_STACK, &job, 1, nullptr, 0) != pdPASS) {
    vSemaphoreDelete(job.done);
    job.done = nullptr;
  }
  if (!job.done) {   // резерв: задачу создать не удалось — прямой вызов, как раньше
    return fr24::fetch_web_live_feed(north, south, west, east, 50, 200, result, error);
  }
  netWaitDepth++;
  while (xSemaphoreTake(job.done, pdMS_TO_TICKS(5)) != pdTRUE) {
    if (netWaitDepth == 1) {
      server.handleClient();
      handleBootButton();
      servicePendingSelect();
      if (clockMode) updateClock();
    }
  }
  netWaitDepth--;
  vSemaphoreDelete(job.done);
  if (netWaitDepth == 0) server.handleClient();
  return job.ok;
}

bool fetchFr24Web(int range) {
  sourceDiagBegin(8);
  srcFr24Web.nextAt = millis() + cfgFr24WebIntervalMs;
  if (sourcePaused(srcFr24Web)) {
    sourceDiagSetError(8, "Пауза после предыдущей ошибки FR24 Live Feed");
    sourceLastResult[8] = 0;
    sourceDiagFinish(8, false);
    return false;
  }
  Serial.printf("FR24 Live Feed memory: free=%u, max_alloc=%u\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  const double r = range > FR24_WEB_MAX_RANGE_KM ? FR24_WEB_MAX_RANGE_KM : (double)range;   // не дальше 500 NM (926 км)
  double cosLat = cos(cfgCenterLat * 0.017453292519943295);
  if (fabs(cosLat) < 0.1) cosLat = 0.1;
  double north = cfgCenterLat + r / 111.195;
  double south = cfgCenterLat - r / 111.195;
  double west = cfgCenterLon - r / (111.195 * cosLat);
  double east = cfgCenterLon + r / (111.195 * cosLat);
  if (north > 90) north = 90;
  if (south < -90) south = -90;
  if (west < -180) west = -180;
  if (east > 180) east = 180;

  fr24::WebFeedResult result;
  std::string error;
  const bool ok = fr24WebFetchServiced((float)north, (float)south, (float)west, (float)east, result, error);
  sourceDiagSetHttpByTag('W', result.http_code);
  if (!ok) {
    if (!error.empty()) sourceDiagSetError(8, error.c_str());
    applyBackoff(srcFr24Web, result.http_code);
    sourceLastResult[8] = 0;
    sourceDiagFinish(8, false);
    Serial.printf("FR24 Live Feed error: %s; free=%u, max_alloc=%u\n", error.c_str(), (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    return false;
  }

  const uint64_t serverNow = result.has_server_time_ms
      ? result.server_time_ms / 1000ULL
      : (uint64_t)time(nullptr);
  int received = 0, accepted = 0;
  // Сначала отбираем подходящие борта, затем берём ближайшие к центру в пределах лимита по памяти.
  // Фиксированный массив: динамической памяти в loop() не выделяем.
  constexpr int kMaxCandidates = 64;
  struct FrCandidate { std::size_t index; double dist; double ageS; double sortKey; };
  FrCandidate candidates[kMaxCandidates];
  int candidateCount = 0;
  for (std::size_t i = 0; i < result.flights.size(); ++i) {
    const fr24::Flight& flight = result.flights[i];
    ++received;
    sourceDiagSeen(8);
    if (!flight.has_flight_id || flight.flight_id == 0 ||
        !flight.has_latitude || !flight.has_longitude ||
        !isfinite(flight.latitude) || !isfinite(flight.longitude) ||
        flight.latitude < -90.0F || flight.latitude > 90.0F ||
        flight.longitude < -180.0F || flight.longitude > 180.0F) continue;

    double ageS = 0;
    if (flight.has_timestamp && serverNow > 0) {
      ageS = (double)serverNow - flight.timestamp;
      if (ageS < 0) ageS = 0;
      if (ageS > MAX_POSITION_AGE_S) continue;
    }
    const double dist = distanceKm(cfgCenterLat, cfgCenterLon,
                                   flight.latitude, flight.longitude);
    if (dist > range || dist > FR24_WEB_MAX_RANGE_KM) continue;   // круг 500 NM, а не квадрат запроса
    if (candidateCount < kMaxCandidates) {
      // Выбранный борт (по ICAO или fr24Id) сортируется первым и не отсекается лимитом по памяти.
      bool isSel = false;
      if (cfgSelectedAircraftIcao.length() > 0) {
        char idText[16];
        snprintf(idText, sizeof(idText), "%lu", (unsigned long)flight.flight_id);
        isSel = strcmp(idText, cfgSelectedAircraftIcao.c_str()) == 0;
        if (!isSel && flight.has_icao_address && flight.icao_address != 0) {
          char hexText[8];
          snprintf(hexText, sizeof(hexText), "%06lx", (unsigned long)flight.icao_address);
          isSel = strcmp(hexText, cfgSelectedAircraftIcao.c_str()) == 0;
        }
      }
      candidates[candidateCount++] = FrCandidate{i, dist, ageS, isSel ? -1.0 : dist};
    }
  }

  // Сортировка по расстоянию (вставками, не более 64 элементов).
  for (int i = 1; i < candidateCount; ++i) {
    FrCandidate c = candidates[i];
    int j = i - 1;
    while (j >= 0 && candidates[j].sortKey > c.sortKey) { candidates[j + 1] = candidates[j]; --j; }
    candidates[j + 1] = c;
  }

  const int keep = min(candidateCount, aircraftLimitByHeap());
  for (int k = 0; k < keep; ++k) {
    const fr24::Flight& flight = result.flights[candidates[k].index];
    const double dist = candidates[k].dist;
    const double ageS = candidates[k].ageS;

    Aircraft a{};
    a.source = 'W';
    snprintf(a.fr24Id, sizeof(a.fr24Id), "%lu", (unsigned long)flight.flight_id);
    setCallsign(a.callsign, flight.callsign.c_str());
    if (flight.has_icao_address && flight.icao_address != 0) {
      char hex[8];
      snprintf(hex, sizeof(hex), "%06lx", (unsigned long)flight.icao_address);
      setIcao(a.icao, hex);   // нижний регистр: иначе sameAircraftKey/выбор борта не совпадают с другими источниками
    }
    a.lat = flight.latitude;
    a.lon = flight.longitude;
    a.altitudeM = flight.has_altitude ? flight.altitude * 0.3048 : -1.0;
    a.speedMps = flight.has_speed ? flight.speed * 0.514444 : -1.0;
    a.track = flight.has_track ? flight.track : 0.0;
    a.trackKnown = flight.has_track;
    a.verticalSpeedMps = NAN;
    a.distanceKm = dist;
    a.ageS = ageS;
    a.positionAgeKnown = flight.has_timestamp;
    a.positionAt = positionAtFromAge(ageS);
    a.reportedAt = millis();
    a.onGroundKnown = flight.has_on_ground;
    a.onGround = flight.has_on_ground && flight.on_ground;
    if (flight.has_registration) copyTextField(a.registration, sizeof(a.registration), flight.registration.c_str());
    if (flight.has_aircraft_type) setAircraftType(a.aircraftType, sizeof(a.aircraftType), flight.aircraft_type.c_str());
    if (flight.has_flight_number) copyTextField(a.flightNumber, sizeof(a.flightNumber), flight.flight_number.c_str());
    if (flight.has_origin) copyTextField(a.originCode, sizeof(a.originCode), flight.origin.c_str());
    if (flight.has_destination) copyTextField(a.destinationCode, sizeof(a.destinationCode), flight.destination.c_str());

    // Как и остальные источники: запись идёт в общий список merged[] (дедупликация, лимит по памяти,
    // защита выбранного борта), а aircraft[] собирается в конце fetchAndDrawFlights().
    upsertAircraft(a);
    ++accepted;
    sourceDiagAcceptedPosition(8, flight.has_timestamp ? ageS : -1.0);
  }

  clearBackoff(srcFr24Web);
  fr24WebLastOkAt = millis();
  sourceLastResult[8] = 1;
  sourceDiagFinish(8, true);
  Serial.printf("FR24 Live Feed: received=%d, shown=%d, bytes=%u, parse_ms=%lu\n",
                received, accepted, (unsigned)result.response_bytes, result.parse_ms);
  return true;
}

bool fetchAndDrawFlights() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi отключён");
    for (int i = 0; i < SOURCE_DIAG_COUNT; ++i) {
      if (sourceDiagIsEnabled(i)) {
        sourceLastResult[i] = 0;
        sourceDiagSetError(i, "Wi-Fi отключён: запрос к источнику невозможен");
      }
    }
    return false;
  }

  static unsigned long sourceHoldUntil = 0;
  if (static_cast<long>(millis() - sourceHoldUntil) < 0) return false;
  bool sourceAnswered = false;
  int range = currentRangeKm();
  // ADS-B источники запрашиваются шире текущего масштаба, чтобы показать точки на краю круга.
  int fetchRange = (EDGE_MARKERS_ENABLED && range * 2 <= EDGE_FETCH_MAX_KM) ? range * 2 : range;

  mergedCount = 0;
  aircraftsDroppedByHeap = 0;
  aircraftsDroppedStale = 0;
  bool dueO = cfgOpenSkyEnabled && millis() >= srcOpenSky.nextAt;
  bool dueA = cfgAdsbFiEnabled && millis() >= srcAdsb.nextAt;
  bool dueP = cfgAirplanesEnabled && millis() >= srcAirplanes.nextAt;
  bool dueL = cfgAdsbLolEnabled && millis() >= srcAdsbLol.nextAt;
  bool dueN = cfgAdsbOneEnabled && millis() >= srcAdsbOne.nextAt;
  bool dueF = cfgFr24Enabled && millis() >= srcFr24.nextAt;
  bool dueS = cfgFr24sEnabled && millis() >= srcFr24s.nextAt;
  bool dueV = cfgFlyItalyEnabled && millis() >= srcFlyItaly.nextAt;
  bool dueT = cfgFr24RestTestEnabled && millis() >= srcFr24RestTest.nextAt;
  bool dueW = cfgFr24WebEnabled && millis() >= srcFr24Web.nextAt;
  // FR24 Live Feed отвечает вовремя — работает один. Нет ответа дольше 10 с сверх интервала — опрашиваем
  // бета-источники (FR24 Standard, затем FR24 REST), если включены, а потом остальные по обычному списку.
  static bool prevWebEnabled = false;
  static bool prevWebLeads = false;
  if (cfgFr24WebEnabled && !prevWebEnabled) { fr24WebLastOkAt = 0; fr24WebWatchSince = millis(); }
  prevWebEnabled = cfgFr24WebEnabled;
  const bool webLeads = fr24WebHealthy();
  if (webLeads != prevWebLeads) {
    prevWebLeads = webLeads;
    Serial.println(webLeads ? "FR24 Live Feed отвечает: остальные источники приостановлены"
                            : "FR24 Live Feed не ответил вовремя: подключаются FR24 Standard, FR24 REST и остальные источники");
  }
  if (webLeads) { dueO = dueA = dueP = dueL = dueN = dueF = dueV = dueS = dueT = false; }
  static uint8_t sourceCursor = 0;
  const uint8_t sourcePriority[10] = {8, 7, 9, 0, 1, 2, 3, 4, 5, 6}; // Live Feed, бета: FR24 Standard, FR24 REST, затем обычные по списку
  bool dueList[10] = {dueO,dueA,dueP,dueL,dueN,dueF,dueV,dueS,dueW,dueT};
  int selectedSource = -1;
  int selectedStep = -1;
  for (uint8_t step = 0; step < 10; ++step) {
    uint8_t candidate = sourcePriority[(sourceCursor + step) % 10];
    if (dueList[candidate]) { selectedSource = candidate; selectedStep = step; break; }
  }
  if (selectedSource < 0) return false;
  sourceCursor = (sourceCursor + selectedStep + 1) % 10;
  dueO = selectedSource == 0; dueA = selectedSource == 1; dueP = selectedSource == 2;
  dueL = selectedSource == 3; dueN = selectedSource == 4; dueF = selectedSource == 5;
  dueV = selectedSource == 6; dueS = selectedSource == 7; dueW = selectedSource == 8; dueT = selectedSource == 9;
  if (!dueO && !dueA && !dueP && !dueL && !dueN && !dueF && !dueV && !dueS && !dueW && !dueT) return false;

  // Причина, по которой adsb.fi не запрашивался в этом цикле. «Ещё не время» — не чаще раза в 30 с.
  static unsigned long adsbSkipLogAt = 0;
  if (cfgAdsbFiEnabled && !(dueA && !buttonEventPending() && !sourcePaused(srcAdsb))) {
    const char* why = buttonEventPending() ? "нажата кнопка" : sourcePaused(srcAdsb) ? "пауза после ошибки" : nullptr;
    if (!why && millis() - adsbSkipLogAt >= 30000UL) { adsbSkipLogAt = millis(); why = "ещё не время до следующего запроса"; }
    if (why) Serial.printf("adsb.fi: запрос пропущен — %s\n", why);
  }
  const bool beginSource[9] = {dueO, dueA, dueP, dueL, dueN, dueF, dueV, dueS, dueW};
  for (int i = 0; i < SOURCE_DIAG_COUNT; ++i) if (beginSource[i]) sourceDiagBegin(i);

  bool okO = !sourceAnswered && dueO && !buttonEventPending() && fetchOpenSky(range);
  if (okO) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }
  bool okA = !sourceAnswered && dueA && !buttonEventPending() && fetchAdsbSource(fetchRange, srcAdsb, 'A', "adsb.fi",
                                     "https://opendata.adsb.fi/api/v3/lat/%.5f/lon/%.5f/dist/%d", cfgAdsbFiIntervalMs);
  if (okA) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }
  bool okP = !sourceAnswered && dueP && !buttonEventPending() && fetchAdsbSource(fetchRange, srcAirplanes, 'P', "airplanes.live",
                                     "http://api.airplanes.live/v2/point/%.5f/%.5f/%d", cfgAirplanesIntervalMs);
  if (okP) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }

  bool okL = !sourceAnswered && dueL && !buttonEventPending() && fetchAdsbSource(fetchRange, srcAdsbLol, 'L', "adsb.lol",
                                     "https://api.adsb.lol/v2/point/%.5f/%.5f/%d", cfgAdsbLolIntervalMs);
  if (okL) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }
  bool okN = !sourceAnswered && dueN && !buttonEventPending() && fetchAdsbSource(fetchRange, srcAdsbOne, 'N', "adsb.one",
                                     "https://api.adsb.one/v2/point/%.5f/%.5f/%d", cfgAdsbOneIntervalMs);
  if (okN) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }
  bool okF = !sourceAnswered && dueF && !buttonEventPending() && fetchFr24(range);
  if (okF) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }
  bool okV = !sourceAnswered && dueV && !buttonEventPending() && fetchFlyItaly(range);
  if (okV) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }
  bool okS = !sourceAnswered && dueS && !buttonEventPending() && fetchFr24Standard(range);
  if (okS) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }

  // FR24 REST — полноценный источник: его записи участвуют в общем merge и отрисовке.
  bool okW = !sourceAnswered && dueW && !buttonEventPending() && fetchFr24Web(range);
  if (okW) { sourceAnswered = true; sourceHoldUntil = millis() + 1000UL; }
  bool okT = !sourceAnswered && dueT && !buttonEventPending() && fetchFr24RestTest(range);
  if (okT) { sourceAnswered = true; sourceHoldUntil = millis() + 15000UL; }

  // Диагностика обновляется только при наступлении времени очередного опроса.
  const bool dueSource[9] = {dueO, dueA, dueP, dueL, dueN, dueF, dueV, dueS, dueW};
  const bool okSource[9] = {okO, okA, okP, okL, okN, okF, okV, okS, okW};
  for (int i = 0; i < SOURCE_DIAG_COUNT; ++i) {
    if (!dueSource[i]) continue;
    sourceLastResult[i] = okSource[i] ? 1 : 0;
    sourceDiagFinish(i, okSource[i]);
  }
  apiStatus = currentSourceStatusText();

  if (!okO && !okA && !okP && !okL && !okN && !okF && !okV && !okS && !okW && !okT) {
    if (!buttonEventPending()) lastApiError = tr("Нет ответа от источников", "No response from sources");
    return false;
  }

  // Всё, что источники вернули в этом цикле, помечаем моментом ответа.
  const unsigned long nowReport = millis();
  for (int i = 0; i < mergedCount; i++) merged[i].reportedAt = nowReport;

  // Время удержания борта, пропавшего из ответа «своего» источника: два интервала самого
  // медленного включённого источника (но 25–90 с). За это время другой источник успевает
  // подтвердить борт; если не подтвердил — борт снимается.
  unsigned long maxIntervalMs = 0;
  if (cfgOpenSkyEnabled && cfgOpenSkyIntervalMs > maxIntervalMs) maxIntervalMs = cfgOpenSkyIntervalMs;
  if (cfgAdsbFiEnabled && cfgAdsbFiIntervalMs > maxIntervalMs) maxIntervalMs = cfgAdsbFiIntervalMs;
  if (cfgAirplanesEnabled && cfgAirplanesIntervalMs > maxIntervalMs) maxIntervalMs = cfgAirplanesIntervalMs;
  if (cfgAdsbLolEnabled && cfgAdsbLolIntervalMs > maxIntervalMs) maxIntervalMs = cfgAdsbLolIntervalMs;
  if (cfgAdsbOneEnabled && cfgAdsbOneIntervalMs > maxIntervalMs) maxIntervalMs = cfgAdsbOneIntervalMs;
  if (cfgFr24Enabled && cfgFr24IntervalMs > maxIntervalMs) maxIntervalMs = cfgFr24IntervalMs;
  if (cfgFr24sEnabled && cfgFr24sIntervalMs > maxIntervalMs) maxIntervalMs = cfgFr24sIntervalMs;
  if (cfgFlyItalyEnabled && FLYITALY_INTERVAL_MS > maxIntervalMs) maxIntervalMs = FLYITALY_INTERVAL_MS;
  if (cfgFr24RestTestEnabled && cfgFr24RestTestIntervalMs > maxIntervalMs) maxIntervalMs = cfgFr24RestTestIntervalMs;
  if (cfgFr24WebEnabled && cfgFr24WebIntervalMs > maxIntervalMs) maxIntervalMs = cfgFr24WebIntervalMs;
  unsigned long graceMs = maxIntervalMs * 2UL + 5000UL;
  if (graceMs < 25000UL) graceMs = 25000UL;
  if (graceMs > 90000UL) graceMs = 90000UL;

  // Источник, который не ответил (или ещё не пора его опрашивать), сохраняем: его борта остаются,
  // пока позиции свежие. Борт, которого нет в свежем ответе своего источника, удерживаем graceMs:
  // иначе он пропадал, если второй источник его знает, но опрашивается позже.
  for (int i = 0; i < aircraftCount; i++) {
    const Aircraft& a = aircraft[i];
    bool failed = (a.source == 'O' && !okO) || (a.source == 'A' && !okA) || (a.source == 'P' && !okP) ||
                  (a.source == 'L' && !okL) || (a.source == 'N' && !okN) || (a.source == 'F' && !okF) ||
                  (a.source == 'V' && !okV) || (a.source == 'S' && !okS) || (a.source == 'T' && !okT) || (a.source == 'W' && !okW);
    const bool inGrace = (nowReport - a.reportedAt) <= graceMs;
    if (!(failed || inGrace) || !aircraftFresh(a)) continue;
    double dist = distanceKm(cfgCenterLat, cfgCenterLon, a.lat, a.lon);
    if (dist > fetchRange) continue;
    Aircraft c = a;
    c.ageS = (millis() - a.positionAt) / 1000.0;
    c.distanceKm = dist;
    upsertAircraft(c);
  }

  // Борта с устаревшей позицией не рисуются, поэтому не занимают место в лимите и не попадают в счётчик.
  {
    int keep = 0;
    for (int i = 0; i < mergedCount; i++) {
      if (!aircraftFresh(merged[i])) {
        if (aircraftsDroppedStale < 5)
          Serial.printf("  устарел: src=%c icao=%s возраст позиции=%lu с\n", merged[i].source,
                        merged[i].icao[0] ? merged[i].icao : "-", (unsigned long)((millis() - merged[i].positionAt) / 1000UL));
        aircraftsDroppedStale++;
        continue;
      }
      if (keep != i) merged[keep] = merged[i];
      keep++;
    }
    mergedCount = keep;
    if (aircraftsDroppedStale > 0) Serial.printf("Отброшено устаревших бортов: %d\n", aircraftsDroppedStale);
  }
  limitAircraftSpatially(range);
  // Диагностика: какие борта исчезли по сравнению с прошлым циклом и почему.
  {
    int vanished = 0;
    for (int i = 0; i < aircraftCount && vanished < 6; i++) {
      bool found = false;
      for (int j = 0; j < mergedCount; j++) if (sameAircraftKey(aircraft[i], merged[j])) { found = true; break; }
      if (found) continue;
      vanished++;
      Serial.printf("  пропал: src=%c icao=%s cs=%s дальность=%.0f км, возраст=%lu с, с ответа=%lu с, лимит=%d\n",
                    aircraft[i].source, aircraft[i].icao[0] ? aircraft[i].icao : "-", aircraft[i].callsign[0] ? aircraft[i].callsign : "-",
                    aircraft[i].distanceKm, (unsigned long)((millis() - aircraft[i].positionAt) / 1000UL),
                    (unsigned long)((millis() - aircraft[i].reportedAt) / 1000UL), aircraftLimitByHeap());
    }
  }
  aircraftCount = mergedCount;
  for (int i = 0; i < mergedCount; i++) aircraft[i] = merged[i];
  recordAircraftTrails();
  lastTrafficCount = 0;
  for (int i = 0; i < mergedCount; i++) {
    if (aircraftFresh(merged[i]) && merged[i].distanceKm <= range && !aircraftHiddenByGroundFilter(merged[i])) lastTrafficCount++;
  }
  haveSuccessfulData = true;
  lastFetchOkAt = millis();

  lastApiError = "";
  Serial.printf("Борта: %d (OpenSky %d, adsb.fi %d, airplanes.live %d, adsb.lol %d, adsb.one %d, FR24 %d, FR24 REST %d), радиус %d км\n",
                mergedCount, okO ? 1 : 0, okA ? 1 : 0, okP ? 1 : 0, okL ? 1 : 0, okN ? 1 : 0, okF ? 1 : 0, okT ? 1 : 0, range);

  if (aircraftsDroppedByHeap > 0)
    Serial.printf("Мало памяти (heap %u): лимит бортов %d, не поместилось %d\n",
                  (unsigned)ESP.getFreeHeap(), aircraftLimitByHeap(), aircraftsDroppedByHeap);
  drawRadarScreen(false);
  return true;
}

// ============================================================
// Кнопка BOOT — управление часами и радаром
// ============================================================

int nextEnabledClockStyle(int current) {
  int enabledCount = 0;
  int onlyStyle = current;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    if (cfgClockMask & (1U << i)) { enabledCount++; onlyStyle = i; }
  }
  if (enabledCount <= 1) return onlyStyle;
  for (int step = 1; step <= CLOCK_STYLE_COUNT; step++) {
    int candidate = (current + step) % CLOCK_STYLE_COUNT;
    if (cfgClockMask & (1U << candidate)) return candidate;
  }
  return current;
}

// Показ отмеченных стилей по кругу: у каждого стиля своё время показа. Автопереключение
// не записывается во flash (запоминается только стиль, выбранный вручную).
void autoRotateClock() {
  if (!cfgClockAuto || !clockAutoActive) return;
  int enabledCount = 0;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    if (cfgClockMask & (1U << i)) enabledCount++;
  }
  if (enabledCount <= 1) return;
  unsigned long durMs = (unsigned long)cfgClockDur[cfgClockStyle] * 1000UL;
  if (millis() - clockStyleSince < durMs) return;
  int ns = nextEnabledClockStyle(cfgClockStyle);
  if (ns == cfgClockStyle) {
    clockStyleSince = millis();
    return;
  }
  cfgClockStyle = ns;
  Serial.printf("Показ по кругу: стиль %d\n", cfgClockStyle + 1);
  drawClockStatic();   // заодно сбрасывает таймер показа
}

// Маленькая картинка стиля часов (для экрана выбора «АВТО»). Центр (x, y), радиус 15.
void drawStyleIcon(int st, int x, int y) {
  const int r = 15;
  tft.fillCircle(x, y, r, 0x0841);
  tft.drawCircle(x, y, r, C_GRAY);
  tft.setTextDatum(textdatum_t::middle_center);
  if (st == 0) {                       // минимал: тонкое кольцо и стрелки
    tft.drawCircle(x, y, r - 3, C_DARKGRN);
    tft.drawLine(x, y, x, y - 9, C_WHITE);
    tft.drawLine(x, y, x + 6, y + 2, C_WHITE);
    tft.fillCircle(x + 9, y - 6, 2, C_GREEN);
  } else if (st == 1) {                // радар: зелёные риски и голубая стрелка
    for (int k = 0; k < 12; k++) {
      float a = k * 30.0f * PI / 180.0f;
      tft.drawLine(x + (int)(sinf(a) * 11), y - (int)(cosf(a) * 11), x + (int)(sinf(a) * 13), y - (int)(cosf(a) * 13), C_GREEN);
    }
    tft.drawLine(x, y, x + 8, y - 6, C_CYAN);
  } else if (st == 2) {                // тёплый: оранжевые метки
    for (int k = 0; k < 4; k++) {
      float a = k * 90.0f * PI / 180.0f;
      tft.drawLine(x + (int)(sinf(a) * 9), y - (int)(cosf(a) * 9), x + (int)(sinf(a) * 13), y - (int)(cosf(a) * 13), C_ORANGE);
    }
    tft.drawLine(x, y, x - 5, y - 6, C_LAVENDER);
    tft.drawLine(x, y, x + 7, y + 1, C_LAVENDER);
  } else if (st == 3) {                // авиагоризонт: небо и земля
    for (int dy = -(r - 2); dy <= (r - 2); dy++) {
      int hw = (int)sqrtf((float)((r - 2) * (r - 2) - dy * dy));
      tft.drawFastHLine(x - hw, y + dy, hw * 2 + 1, dy < 0 ? 0x249F : 0x8A03);
    }
    tft.drawFastHLine(x - 7, y + 1, 15, C_YELLOW);
    tft.fillTriangle(x - 3, y - 14, x + 3, y - 14, x, y - 10, C_ORANGE);
  } else if (st == 4) {                // высотомер: деления и стрелки
    for (int k = 0; k < 10; k++) {
      float a = k * 36.0f * PI / 180.0f;
      tft.drawLine(x + (int)(sinf(a) * 10), y - (int)(cosf(a) * 10), x + (int)(sinf(a) * 13), y - (int)(cosf(a) * 13), C_WHITE);
    }
    tft.drawLine(x, y, x + 7, y - 5, C_WHITE);
    tft.drawLine(x, y, x - 2, y - 9, C_WHITE);
  } else if (st == 5) {                // гирокомпас: N и оранжевый индекс
    tft.fillTriangle(x - 3, y - 14, x + 3, y - 14, x, y - 9, C_ORANGE);
    tft.setFont(&fonts::Font0);
    tft.setTextColor(C_WHITE, 0x0841);
    tft.drawString("N", x, y + 2);
    tft.setFont(nullptr);
  } else if (st == 6) {                // хронограф: треугольник на 12, два малых циферблата
    tft.fillTriangle(x - 3, y - 14, x + 3, y - 14, x, y - 9, C_ORANGE);
    tft.drawCircle(x - 6, y + 2, 3, C_GRAY);
    tft.drawCircle(x + 6, y + 2, 3, C_GRAY);
    tft.drawLine(x, y, x + 6, y - 6, C_WHITE);
    tft.drawLine(x, y, x - 4, y - 5, C_WHITE);
  } else if (st == 7) {                // ночной прибор: зелёное кольцо и точка
    tft.drawCircle(x, y, r - 3, C_GREEN);
    tft.fillCircle(x + 7, y - 8, 2, C_GREEN);
    tft.drawLine(x, y, x, y - 8, C_GREEN);
  } else if (st == 8) {                // ILS: перекрестие и точка
    tft.drawFastHLine(x - 11, y, 23, C_GRAY);
    tft.drawFastVLine(x, y - 11, 23, C_GRAY);
    tft.drawFastVLine(x + 4, y - 10, 21, 0xF81F);
    tft.drawFastHLine(x - 10, y - 3, 21, 0xF81F);
    tft.fillCircle(x + 4, y - 3, 3, C_ORANGE);
  } else if (st == 9) {                // транспондер: код
    tft.drawRoundRect(x - 12, y - 8, 25, 17, 3, C_GRAY);
    tft.setFont(&fonts::Font0);
    tft.setTextColor(C_ORANGE, 0x0841);
    tft.drawString("7000", x, y);
    tft.setFont(nullptr);
  } else if (st == 10) {               // TERRAIN: коричневый рельеф с оранжевым контуром и самолёт
    for (int k = -10; k <= 9; k += 2) {
      int h = 5 + (int)lroundf(3.0f * sinf(k * 0.45f)) + 3;
      tft.fillRect(x + k, y + 10 - h, 2, h, (uint16_t)0x3942);
      tft.drawFastHLine(x + k, y + 10 - h, 2, (uint16_t)0xFD80);
    }
    tft.fillTriangle(x, y - 6, x - 4, y, x + 4, y, C_WHITE);
  } else if (st == 13) {               // метеостанция — рамка с тремя строками данных
    tft.drawRoundRect(x - 13, y - 9, 26, 18, 3, C_CYAN);
    tft.drawFastHLine(x - 9, y - 4, 18, C_GREEN);
    tft.drawFastHLine(x - 9, y, 18, C_GREEN);
    tft.drawFastHLine(x - 9, y + 4, 18, C_GREEN);
  } else if (st == 11) {               // погода: ветер — роза и стрелка
    for (int k = 0; k < 4; k++) {
      float a = k * 90.0f * PI / 180.0f;
      tft.drawLine(x + (int)(sinf(a) * 10), y - (int)(cosf(a) * 10), x + (int)(sinf(a) * 13), y - (int)(cosf(a) * 13), C_GREEN);
    }
    tft.drawLine(x - 7, y + 6, x + 6, y - 7, C_CYAN);
    tft.fillTriangle(x + 6, y - 7, x + 1, y - 6, x + 6, y - 1, C_CYAN);
  } else {                             // погода: метео — шкала температуры и окно QNH
    for (int k = 0; k < 5; k++) {
      float a = (-120.0f + k * 60.0f) * PI / 180.0f;
      tft.drawLine(x + (int)(sinf(a) * 10), y - (int)(cosf(a) * 10), x + (int)(sinf(a) * 13), y - (int)(cosf(a) * 13), C_ORANGE);
    }
    tft.drawRoundRect(x - 7, y + 2, 14, 7, 2, C_WHITE);
    tft.fillTriangle(x, y - 3, x - 3, y + 6, x + 3, y + 6, C_WHITE);
  }
  tft.setTextDatum(textdatum_t::middle_center);
}

// Экран выбора «АВТО»: картинка с приборами всех отмеченных стилей по кругу.
// Показывается только при листании кнопкой, пока выбран этот пункт.
void drawAutoSelectScreen() {
  tft.clearClipRect();
  tft.fillScreen(C_BG);
  tft.drawCircle(CX, CY, 117, C_GRAY);
  tft.drawCircle(CX, CY, 109, C_DARKGRN);
  int n = 0;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    if (cfgClockMask & (1U << i)) n++;
  }
  int idx = 0;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    if (!(cfgClockMask & (1U << i))) continue;
    float a = (n > 0 ? idx * 360.0f / n : 0.0f) * PI / 180.0f;
    drawStyleIcon(i, CX + (int)lroundf(sinf(a) * 82.0f), CY - (int)lroundf(cosf(a) * 82.0f));
    idx++;
  }
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setFont(&fonts::Font4);
  tft.setTextColor(C_ORANGE, C_BG);
  tft.drawString("AUTO", CX, CY - 16);
  tft.setFont(&fonts::lgfxJapanGothic_16);
  tft.setTextColor(C_WHITE, C_BG);
  tft.drawString(tr("по кругу", "loop"), CX, CY + 10);
  tft.setFont(&fonts::lgfxJapanGothic_12);
  tft.setTextColor(C_GRAY, C_BG);
  tft.drawString(tr("подтверждение через пару секунд", "starts in a moment"), CX, CY + 30);
  tft.setFont(nullptr);
}

// Выбор «АВТО» подтверждён (кнопку не нажимали): запускаем показ по кругу с первого отмеченного стиля.
void commitAutoSelect() {
  autoSelectPending = false;
  clockAutoActive = true;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    if (cfgClockMask & (1U << i)) { cfgClockStyle = i; break; }
  }
  preferences.begin("deskradar", false);
  preferences.putInt("clockautoact", 1);
  preferences.end();
  Serial.println("Показ по кругу включён");
  drawClockStatic();
}

// Страницы листания: отмеченные стили по порядку, затем пункт «АВТО» (если включён показ по кругу).
int nextClockPage(int page, bool autoSlot) {
  for (int step = 1; step <= CLOCK_STYLE_COUNT + 1; step++) {
    int cand = (page + step) % (CLOCK_STYLE_COUNT + 1);
    if (cand == CLOCK_STYLE_COUNT) {
      if (autoSlot) return cand;
    } else if (cfgClockMask & (1U << cand)) {
      return cand;
    }
  }
  return page;
}

// Короткое нажатие в режиме часов.
void handleClockPress(int steps) {
  int enabledCount = 0;
  for (int i = 0; i < CLOCK_STYLE_COUNT; i++) {
    if (cfgClockMask & (1U << i)) enabledCount++;
  }
  bool autoSlot = cfgClockAuto && enabledCount >= 2;
  bool wasPending = autoSelectPending;
  int page = autoSelectPending ? CLOCK_STYLE_COUNT : cfgClockStyle;
  for (int i = 0; i < steps; i++) page = nextClockPage(page, autoSlot);

  if (page == CLOCK_STYLE_COUNT) {
    autoSelectPending = true;
    autoSelectAt = millis();
    Serial.println("Выбор: АВТО (показ по кругу)");
    drawAutoSelectScreen();
    return;
  }

  bool wasAuto = clockAutoActive;
  autoSelectPending = false;
  clockAutoActive = false;
  if (!wasPending && !wasAuto && page == cfgClockStyle) return;   // нечего менять
  cfgClockStyle = page;
  preferences.begin("deskradar", false);
  preferences.putInt("clockstyle", cfgClockStyle);
  preferences.putInt("clockautoact", 0);
  preferences.end();
  Serial.printf("Стиль часов переключён: %d\n", cfgClockStyle + 1);
  drawClockStatic();
  updateClock();
}

// ---------- Листание масштабов радара кнопкой (дополнительная функция) ----------

// Следующий отмеченный масштаб (без пункта «АВТО»). cur = -1 — «текущий не из списка».
int nextScaleIndex(int cur) {
  for (int step = 1; step <= RADII_COUNT; step++) {
    int cand = (((cur + step) % RADII_COUNT) + RADII_COUNT) % RADII_COUNT;
    if (cfgScaleMask & (1U << cand)) return cand;
  }
  return cur >= 0 ? cur : 0;
}

// Страницы листания: отмеченные масштабы по порядку, затем «АВТО» (если включён показ по кругу).
int nextScalePage(int page, bool autoSlot, bool randomSlot) {
  const int n = RADII_COUNT + 3;
  // В конце списка — только пункт другого аэропорта: на домашнем «Случайный», на случайном «Домашний».
  const int airportItem = inRandomAirport ? RADII_COUNT + 2 : RADII_COUNT + 1;
  for (int step = 1; step <= n; step++) {
    int cand = (((page + step) % n) + n) % n;
    if (cand == RADII_COUNT) {
      if (autoSlot) return cand;
    } else if (cand == RADII_COUNT + 1 || cand == RADII_COUNT + 2) {
      if (randomSlot && cand == airportItem) return cand;
    } else if (cfgScaleMask & (1U << cand)) {
      return cand;
    }
  }
  return page;
}

int scaleEnabledCount() {
  int n = 0;
  for (int i = 0; i < RADII_COUNT; i++) {
    if (cfgScaleMask & (1U << i)) n++;
  }
  return n;
}

// Строка экрана пункта листания: заглавными, как название города сверху.
void drawPagerLine(const String& text, int y) {
  // Тот же способ вывода, что у экрана пункта в 1.1.75 (он показывался), только заглавными.
  tft.setFont(&fonts::lgfxJapanGothic_12);
  tft.setTextColor(C_WHITE, C_BG);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.drawString(toUpperRu(text), CX, y);
}

// Экран выбора «АВТО» для масштабов: радар в центре и отмеченные масштабы значками по кругу.
void drawScaleAutoScreen() {
  tft.clearClipRect();
  tft.fillScreen(C_BG);
  tft.drawCircle(CX, CY, 117, C_GRAY);
  tft.drawCircle(CX, CY, 109, C_DARKGRN);
  // Радар: кольца, перекрестие и «луч».
  for (int r = 20; r <= 60; r += 20) tft.drawCircle(CX, CY, r, C_DARKGRN);
  tft.drawFastHLine(CX - 60, CY, 121, C_DARKGRN);
  tft.drawFastVLine(CX, CY - 60, 121, C_DARKGRN);
  tft.drawLine(CX, CY, CX + 42, CY - 42, C_GREEN);
  tft.fillTriangle(CX + 22, CY + 28, CX + 18, CY + 36, CX + 26, CY + 36, C_ORANGE);
  tft.fillTriangle(CX - 30, CY - 18, CX - 34, CY - 10, CX - 26, CY - 10, C_ORANGE);
  // Значки масштабов по кругу.
  int n = scaleEnabledCount();
  int idx = 0;
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setFont(&fonts::Font0);
  for (int i = 0; i < RADII_COUNT; i++) {
    if (!(cfgScaleMask & (1U << i))) continue;
    float a = (n > 0 ? idx * 360.0f / n : 0.0f) * PI / 180.0f;
    int x = CX + (int)lroundf(sinf(a) * 86.0f);
    int y = CY - (int)lroundf(cosf(a) * 86.0f);
    tft.fillCircle(x, y, 15, 0x0841);
    tft.drawCircle(x, y, 15, C_GRAY);
    int v = (cfgUnits == 1) ? (int)lroundf(RADII_KM[i] / 1.609344) : RADII_KM[i];
    tft.setTextColor(C_WHITE, 0x0841);
    tft.drawString(String(v), x, y);
    idx++;
  }
  tft.setFont(&fonts::Font4);
  tft.setTextColor(C_ORANGE, C_BG);
  tft.drawString("AUTO", CX, CY - 4);
  tft.setFont(&fonts::lgfxJapanGothic_12);
  tft.setTextColor(C_WHITE, C_BG);
  tft.drawString(tr("масштабы по кругу", "scales loop") + (cfgUnits == 1 ? " mi" : " km"), CX, CY + 20);
  tft.setFont(nullptr);
}

// Экран пункта «Случайный аэропорт»: подтверждается паузой, как «АВТО».
void drawRandomAptScreen(bool home) {
  tft.clearClipRect();
  tft.fillScreen(C_BG);
  tft.drawCircle(CX, CY, 117, C_GRAY);
  tft.drawCircle(CX, CY, 109, C_DARKGRN);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setFont(&fonts::Font4);
  tft.setTextColor(C_ORANGE, C_BG);
  tft.drawString(home ? "H" : "?", CX, CY - 72);
  // Надписи заглавными, тем же шрифтом и интервалом, что название города вверху.
  drawPagerLine(tr("ДЛЯ ВЫБОРА", "TO SELECT"), CY - 40);
  drawPagerLine(home ? tr("ДОМАШНЕГО АЭРОПОРТА", "HOME AIRPORT") : tr("СЛУЧАЙНОГО АЭРОПОРТА", "RANDOM AIRPORT"), CY - 20);
  drawPagerLine(tr("НИЧЕГО НЕ НАЖИМАЙТЕ", "PRESS NOTHING"), CY + 2);
  drawPagerLine(tr("4 СЕК", "FOR 4 SECONDS"), CY + 22);
  tft.setFont(nullptr);
  tft.setFont(nullptr);
}

// Выбор «АВТО» подтверждён: запускаем показ масштабов по кругу с первого отмеченного.
void commitScaleAuto() {
  scaleSelectPending = false;
  scaleAutoActive = true;
  for (int i = 0; i < RADII_COUNT; i++) {
    if (cfgScaleMask & (1U << i)) { radiusIndex = i; break; }
  }
  preferences.begin("deskradar", false);
  preferences.putInt("scautoact", 1);
  preferences.end();
  scaleSince = millis();
  Serial.println("Масштабы радара: показ по кругу включён");
  drawRadarScreen(true);
  scaleRefetchAt = millis() + 300;
}

// Показ масштабов по кругу: у каждого масштаба своё время показа.
void autoRotateScale() {
  if (clockMode || scaleSelectPending || randomSelectPending || !cfgScaleAuto || !scaleAutoActive || cfgTrackSelected) return;
  if (scaleEnabledCount() < 2) return;
  int cur = (radiusIndex < RADII_COUNT) ? radiusIndex : 0;
  if (millis() - scaleSince < (unsigned long)cfgScaleDur[cur] * 1000UL) return;
  scaleSince = millis();
  int ns = nextScaleIndex(radiusIndex < RADII_COUNT ? radiusIndex : -1);
  if (ns == radiusIndex) return;
  radiusIndex = ns;
  Serial.printf("Масштаб по кругу: %d км\n", currentRangeKm());
  drawRadarScreen(false);
  scaleRefetchAt = millis() + 300;
}

// Стираем и обновляем только подпись масштаба. Сетка и самолёты остаются на экране.
void drawScaleLabelOnly() {
  radarCanvas.clearClipRect();
  radarCanvas.fillRect(88, 211, 64, 12, C_BG);
  radarCanvas.setTextDatum(textdatum_t::middle_center);
  radarCanvas.setTextColor(C_SCALE_GREEN, C_BG);
  radarCanvas.drawString(rangeText(currentRangeKm()), CX, 216, 1);
}

// Короткое нажатие в режиме радара: листание отмеченных масштабов и пункта «АВТО».
// Если листание отключено в настройках, кнопка в радаре ничего не делает.
void handleRadarPress(int steps) {
  if (!cfgScalePaging) return;
  int enabledCount = scaleEnabledCount();
  if (enabledCount == 0) return;
  bool autoSlot = cfgScaleAuto && enabledCount >= 2;
  bool randomSlot = cfgRandomAptOn;
  bool wasPending = scaleSelectPending;
  int page = scaleSelectPending ? RADII_COUNT
           : randomSelectPending ? (airportPickIsHome ? RADII_COUNT + 2 : RADII_COUNT + 1)
           : (lastPagerSlot >= RADII_COUNT) ? lastPagerSlot   // продолжаем с пункта АВТО / случайного / домашнего
           : ((radiusIndex < RADII_COUNT) ? radiusIndex : -1);
  for (int i = 0; i < steps; i++) page = nextScalePage(page, autoSlot, randomSlot);

  if (page == RADII_COUNT + 1 || page == RADII_COUNT + 2) {
    scaleSelectPending = false;
    randomSelectPending = true;
    airportPickIsHome = (page == RADII_COUNT + 2);
    randomSelectAt = millis();
    Serial.println(airportPickIsHome ? "Выбор: домашний аэропорт" : "Выбор: случайный аэропорт");
    pendingScreenDirty = true;             // рисуем, когда кнопку перестали нажимать: при листании не мелькает
    pendingScreenAt = millis();
    lastPagerSlot = page;
    return;
  }
  randomSelectPending = false;

  if (page == RADII_COUNT) {
    scaleSelectPending = true;
    scaleSelectAt = millis();
    Serial.println("Выбор масштаба: АВТО");
    pendingScreenDirty = true;             // рисуем, когда кнопку перестали нажимать: при листании не мелькает
    pendingScreenAt = millis();
    lastPagerSlot = page;
    return;
  }

  bool wasAuto = scaleAutoActive;
  scaleSelectPending = false;
  scaleAutoActive = false;
  if (!wasPending && !wasAuto && page == radiusIndex) return;
  radiusIndex = page;
  lastPagerSlot = page;
  // Ручной выбор масштаба становится масштабом по умолчанию и переживает отключение питания.
  cfgDefaultRadiusIndex = page;
  cfgCustomRangeKm = 0;
  scalePersistPending = true;
  scalePersistAt = millis() + 1200;
  scaleSince = millis();
  Serial.printf("BOOT нажата. Новый радиус: %d км\n", currentRangeKm());
  // Сразу обновляем только подпись масштаба; сетка и борта остаются без перерисовки.
  drawScaleLabelOnly();
  // Свежие данные запрашиваем после паузы в нажатиях.
  scaleRefetchAt = millis() + 1200;
}

// ---------- Автопоиск самолётов ----------
// Следующий по возрастанию масштаб из списка, но не больше SEARCH_MAX_KM. -1 — искать дальше некуда.
int searchNextIndex() {
  int curKm = currentRangeKm();
  for (int i = 0; i < RADII_COUNT; i++) {
    if (RADII_KM[i] > curKm && RADII_KM[i] <= SEARCH_MAX_KM) return i;
  }
  return -1;
}

// Если на экране нет ни одного самолёта заданное время, переходим на следующий масштаб и ждём там столько же,
// и так до 400 км. Как только самолёт появился, остаёмся на этом масштабе. Если самолёты снова пропали
// на то же время, поиск продолжается с текущего масштаба вверх.
void autoSearchRange() {
  static int lastIdx = -2;
  if (clockMode || apMode || scaleSelectPending || randomSelectPending || scaleAutoActive || !cfgSearchEnabled || cfgCountScaleOn || cfgTrackSelected) {
    searchEmptySince = millis();
    lastIdx = radiusIndex;
    return;
  }
  if (radiusIndex != lastIdx) {            // масштаб сменили кнопкой или вручную — отсчёт заново
    lastIdx = radiusIndex;
    searchEmptySince = millis();
    return;
  }
  bool dataFresh = (lastFetchOkAt != 0) && (millis() - lastFetchOkAt < 180000UL);
  if (!dataFresh || lastTrafficCount > 0) {   // нет свежих данных или самолёты есть — стоим на месте
    searchEmptySince = millis();
    return;
  }
  if (millis() - searchEmptySince < (unsigned long)cfgSearchMin * 60000UL) return;
  searchEmptySince = millis();
  int ni = searchNextIndex();
  if (ni < 0) return;                       // уже 400 км (или больше): дальше не ищем
  radiusIndex = ni;
  lastIdx = ni;
  scaleSince = millis();
  Serial.printf("Автопоиск: самолётов нет %d мин, новый масштаб %d км\n", cfgSearchMin, currentRangeKm());
  drawRadarScreen(false);
  scaleRefetchAt = millis() + 300;
}

// Короткое нажатие: в часах — следующий отмеченный стиль; в радаре — смена масштаба.
// steps — сколько нажатий накопилось (при частых нажатиях рисуем один раз).
void handleShortPress(int steps) {
  if (clockMode) {
    handleClockPress(steps);
    return;
  }

  handleRadarPress(steps);
}

// Часы: полная отрисовка только при входе в режим, дальше — точечные обновления.
int clkLastSec = -1;
int clkLastKey = -1;   // час*60+минута; -2 — времени нет
int clkLastYday = -1;

// Start every boot with a known fallback. It remains active until a browser sync
// or an actual SNTP response arrives, even if a software reset retained an old clock value.
void initializeFallbackClockTime() {
  applyLocalTimezone();
  clockTimeSynced = false;
  struct tm fallbackTm;
  memset(&fallbackTm, 0, sizeof(fallbackTm));
  fallbackTm.tm_year = 126; // 2026
  fallbackTm.tm_mon = 0;    // January
  fallbackTm.tm_mday = 1;
  fallbackTm.tm_hour = 11;
  fallbackTm.tm_min = 11;
  fallbackTm.tm_sec = 0;
  const time_t fallbackEpoch = mktime(&fallbackTm); // local time -> Unix epoch
  if (fallbackEpoch > 0) {
    struct timeval tv;
    tv.tv_sec = fallbackEpoch;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
  }
  clockTimeSynced = false;
  clkLastKey = -1;
  clkLastSec = -1;
  clkLastYday = -1;
}

uint16_t clockTimeColor() {
  if (cfgClockStyle == 0 || cfgClockStyle == 3 || cfgClockStyle == 4 || cfgClockStyle == 5 || cfgClockStyle == 6) return C_WHITE;
  if (cfgClockStyle == 7) return C_GREEN;
  return cfgClockStyle == 1 ? C_CYAN : C_ORANGE;
}

uint16_t clockLabelColor() {
  // Дата на авиагоризонте намеренно белая, как просил пользователь.
  if (cfgClockStyle == 4 || cfgClockStyle == 5 || cfgClockStyle == 6) return C_GRAY;
  if (cfgClockStyle == 3) return C_WHITE;
  if (cfgClockStyle == 7) return C_GREEN;
  return cfgClockStyle == 0 ? C_GREEN : (cfgClockStyle == 1 ? C_WHITE : C_LAVENDER);
}

// ============================================================
// Приборные циферблаты (авиагоризонт, высотомер, хронограф)
// Экран собирается горизонтальными полосами в спрайте в памяти и выводится на дисплей
// одним блоком. Ничего не стирается и не перекрашивается на глазах: нет мерцания.
// ============================================================

const int BAND_H = 32;                 // высота полосы; спрайт 240x32x2 байта ≈ 15 КБ
lgfx::LGFX_Sprite bandSpr(&tft);
bool bandSprTried = false;
bool bandSprOk = false;

bool ensureBandSprite() {
  if (!bandSprTried) {
    bandSprTried = true;
    bandSpr.setColorDepth(16);
    bandSprOk = (bandSpr.createSprite(SCREEN_W, BAND_H) != nullptr);
    Serial.printf("Спрайт полосы %dx%d: %s (heap=%u)\n", SCREEN_W, BAND_H,
                  bandSprOk ? "создан" : "нет памяти, рисуем напрямую", (unsigned)ESP.getFreeHeap());
  }
  return bandSprOk;
}

void releaseBandSprite() {
  if (bandSprOk) bandSpr.deleteSprite();
  bandSprOk = false;
  bandSprTried = false;
}

// Стрелка из параллельных линий (толщина по горизонтали). yOff — смещение полосы по Y.
void bandHand(lgfx::LGFXBase& g, int yOff, float degrees, int length, int backLength, uint16_t color, int width) {
  float a = degrees * PI / 180.0f;
  int x1 = CX - (int)(sinf(a) * backLength);
  int y1 = CY + (int)(cosf(a) * backLength) - yOff;
  int x2 = CX + (int)(sinf(a) * length);
  int y2 = CY - (int)(cosf(a) * length) - yOff;
  for (int w = -width / 2; w <= width / 2; ++w) {
    g.drawLine(x1 + w, y1, x2 + w, y2, color);
  }
}

// Сужающаяся стрелка-ромб с хвостом. Центр (cxp, cyp) — в экранных координатах.
void bandTaperHand(lgfx::LGFXBase& g, int yOff, float cxp, float cyp, float degrees,
                   float length, float tail, float halfW, uint16_t color) {
  float a = degrees * PI / 180.0f;
  float dx = sinf(a), dy = -cosf(a);
  float px = cosf(a), py = sinf(a);
  float oyf = (float)yOff;
  int tx = (int)lroundf(cxp + dx * length), ty = (int)lroundf(cyp + dy * length - oyf);
  int lx = (int)lroundf(cxp + px * halfW),  ly = (int)lroundf(cyp + py * halfW - oyf);
  int rx = (int)lroundf(cxp - px * halfW),  ry = (int)lroundf(cyp - py * halfW - oyf);
  int bx = (int)lroundf(cxp - dx * tail),   by = (int)lroundf(cyp - dy * tail - oyf);
  g.fillTriangle(tx, ty, lx, ly, rx, ry, color);
  g.fillTriangle(bx, by, lx, ly, rx, ry, color);
}

// Авиагоризонт: небо/земля, шкала крена, метки тангажа, силуэт самолёта и верхний индекс.
void paintHorizon(lgfx::LGFXBase& g, int yOff, int rs, int re, float bankDeg, float pitchDeg) {
  const int r = 108;
  const int lcy = CY - yOff;
  const float bank = bankDeg * PI / 180.0f;
  const float sb = sinf(bank), cb = cosf(bank);
  const float pitch = pitchDeg * 2.0f;
  for (int sy = rs; sy < re; ++sy) {
    int dy = sy - CY;
    if (dy < -r || dy > r) continue;
    int ly = sy - yOff;
    int half = (int)sqrtf((float)(r * r - dy * dy));
    if (fabsf(sb) < 0.015f) {
      float v = dy * cb + pitch;
      g.drawFastHLine(CX - half, ly, half * 2 + 1, v < 0 ? 0x249F : 0x8A03);
    } else {
      float crossX = ((dy * cb) + pitch) / sb;
      int split = (int)lroundf(crossX);
      split = constrain(split, -half - 1, half + 1);
      int splitX = constrain(split, -half - 1, half);
      // v = -dx*sin(bank) + dy*cos(bank) + pitch; v<0 — небо.
      uint16_t leftCol = (sb > 0) ? 0x8A03 : 0x249F;
      uint16_t rightCol = (sb > 0) ? 0x249F : 0x8A03;
      if (splitX > -half) g.drawFastHLine(CX - half, ly, splitX + half + 1, leftCol);
      if (splitX < half) g.drawFastHLine(CX + splitX + 1, ly, half - splitX, rightCol);
    }
  }
  g.drawCircle(CX, lcy, 109, C_WHITE);
  // Шкала крена.
  for (int deg = -60; deg <= 60; deg += 10) {
    float a = deg * PI / 180.0f;
    int r1 = (abs(deg) % 30 == 0) ? 91 : 97;
    g.drawLine(CX + (int)(sinf(a) * r1), lcy - (int)(cosf(a) * r1),
               CX + (int)(sinf(a) * 103), lcy - (int)(cosf(a) * 103), C_WHITE);
  }
  // Метки тангажа перемещаются вместе с виртуальным горизонтом.
  for (int p = -20; p <= 20; p += 10) {
    if (p == 0) continue;
    float a = (p * 2.0f + pitchDeg * 2.0f) * PI / 180.0f;
    int y = CY - (int)lroundf(sinf(a) * 25.0f);
    int half = (abs(p) == 10) ? 17 : 24;
    if (y > CY - 65 && y < CY + 65) {
      g.drawFastHLine(CX - half, y - yOff, half * 2, C_WHITE);
    }
  }
  // Самолёт и верхний индекс закреплены относительно корпуса.
  g.fillRect(CX - 39, lcy - 3, 25, 6, C_YELLOW);
  g.fillRect(CX + 14, lcy - 3, 25, 6, C_YELLOW);
  g.fillRect(CX - 14, lcy - 2, 28, 4, C_YELLOW);
  g.fillTriangle(CX - 4, lcy - 2, CX + 4, lcy - 2, CX, lcy + 7, C_YELLOW);
  g.fillTriangle(CX - 7, lcy - 101, CX + 7, lcy - 101, CX, lcy - 89, C_ORANGE);
}

// Высотомер самолёта (трёхстрелочный): шкала 0–9 с пятью делениями между цифрами, двойной обод,
// надпись ALT, полосатый сектор, окно ЧЧ:ММ справа (изменившиеся цифры прокручиваются вверх),
// лента секунд снизу (как лента высоты: числа плавно плывут вверх, указатель неподвижен),
// короткая широкая стрелка (часы), средняя со стрелкой на конце (минуты) и тонкая длинная с противовесом (секунды).
void paintAltimeter(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 117, C_GRAY);
  g.drawCircle(CX, lcy, 115, C_GRAY);

  // Шкала: 50 делений, широкая метка у каждой цифры.
  for (int i = 0; i < 50; ++i) {
    float a = i * 7.2f * PI / 180.0f;
    float sn = sinf(a), cs = cosf(a);
    if (i % 5 == 0) {
      for (int w = -1; w <= 1; ++w) {
        int ox = (int)lroundf(cs * w), oy = (int)lroundf(sn * w);
        g.drawLine(CX + (int)(sn * 95) + ox, lcy - (int)(cs * 95) + oy,
                   CX + (int)(sn * 110) + ox, lcy - (int)(cs * 110) + oy, C_WHITE);
      }
    } else {
      g.drawLine(CX + (int)(sn * 103), lcy - (int)(cs * 103),
                 CX + (int)(sn * 110), lcy - (int)(cs * 110), C_WHITE);
    }
  }

  // Цифры 0–9.
  g.setTextDatum(textdatum_t::middle_center);
  g.setTextColor(C_WHITE);
  g.setFont(&fonts::Font4);
  for (int n = 0; n < 10; n++) {
    float a = n * 36.0f * PI / 180.0f;
    g.drawString(String(n), CX + (int)(sinf(a) * 80), lcy - (int)(cosf(a) * 80));
  }

  // Полосатый сектор между 9 и 0 (как флаг «ниже 10 000 футов»).
  for (int k = 0; k < 6; ++k) {
    float a0 = (-34.0f + k * 6.0f) * PI / 180.0f;
    float a1 = a0 + 3.0f * PI / 180.0f;
    int ix0 = CX + (int)(sinf(a0) * 54), iy0 = lcy - (int)(cosf(a0) * 54);
    int ox0 = CX + (int)(sinf(a0) * 64), oy0 = lcy - (int)(cosf(a0) * 64);
    int ix1 = CX + (int)(sinf(a1) * 54), iy1 = lcy - (int)(cosf(a1) * 54);
    int ox1 = CX + (int)(sinf(a1) * 64), oy1 = lcy - (int)(cosf(a1) * 64);
    g.fillTriangle(ix0, iy0, ox0, oy0, ox1, oy1, C_WHITE);
    g.fillTriangle(ix0, iy0, ox1, oy1, ix1, iy1, C_WHITE);
  }

  // Надпись ALT.
  g.setFont(&fonts::Font2);
  g.setTextColor(C_WHITE);
  g.drawString("ALT", CX, lcy - 36);

  // Окно ЧЧ:ММ справа. Изменившиеся цифры прокручиваются вверх, как в механическом счётчике:
  // старая уходит вверх, новая поднимается снизу.
  const int dw = g.textWidth("0");
  const int cw = g.textWidth(":");
  const int ww = 4 * dw + cw + 8;
  const int wh = 22;
  const int wx = CX + 12;
  const int wy = lcy - wh / 2;
  g.fillRect(wx, wy, ww, wh, C_BG);
  g.drawRect(wx, wy, ww, wh, C_WHITE);
  g.setClipRect(wx + 1, wy + 1, ww - 2, wh - 2);   // цифры не выходят за рамку окна
  g.setTextDatum(textdatum_t::middle_center);
  g.setTextColor(C_WHITE);
  int nd[4] = {0, 0, 0, 0};
  int od[4] = {0, 0, 0, 0};
  if (c.timeOk) {
    nd[0] = c.hh / 10; nd[1] = c.hh % 10; nd[2] = c.mm / 10; nd[3] = c.mm % 10;
    od[0] = c.ohh / 10; od[1] = c.ohh % 10; od[2] = c.omm / 10; od[3] = c.omm % 10;
  }
  const int stepH = 16;
  int xx = wx + 4;
  for (int i = 0; i < 4; ++i) {
    int cxd = xx + dw / 2;
    if (!c.timeOk) {
      g.drawString("-", cxd, lcy);
    } else if (nd[i] == od[i] || c.animP >= 1.0f) {
      g.drawString(String(nd[i]), cxd, lcy);
    } else {
      int offOld = -(int)lroundf(c.animP * stepH);
      int offNew = (int)lroundf((1.0f - c.animP) * stepH);
      g.drawString(String(od[i]), cxd, lcy + offOld);
      g.drawString(String(nd[i]), cxd, lcy + offNew);
    }
    xx += dw;
    if (i == 1) {
      g.drawString(":", xx + cw / 2, lcy);
      xx += cw;
    }
  }
  g.clearClipRect();

  // Лента секунд снизу: числа плавно плывут вверх, рамка-указатель по центру неподвижна.
  const int tw = 30, th = 50;
  const int tx = CX - tw / 2;
  const int ty = lcy + 14;
  const int tcy = ty + th / 2;
  const float pitchPx = 16.0f;
  g.fillRect(tx, ty, tw, th, C_BG);
  g.drawRect(tx, ty, tw, th, C_GRAY);
  g.setClipRect(tx + 1, ty + 1, tw - 2, th - 2);
  float pos = c.timeOk ? (c.ss + c.secFrac) : 0.0f;
  int base = (int)floorf(pos);
  g.setTextDatum(textdatum_t::middle_center);
  for (int k = -2; k <= 3; ++k) {
    int sv = (((base + k) % 60) + 60) % 60;
    float yy = tcy + ((base + k) - pos) * pitchPx;
    int iy = (int)lroundf(yy);
    g.drawFastHLine(tx + 1, iy, 4, C_WHITE);
    char nb[4];
    snprintf(nb, sizeof(nb), "%02d", sv);
    g.setTextColor(fabsf(yy - tcy) < pitchPx * 0.5f ? C_WHITE : 0x8410);
    if (c.timeOk) g.drawString(nb, tx + tw / 2 + 2, iy);
  }
  if (!c.timeOk) {
    g.setTextColor(C_GRAY);
    g.drawString("--", tx + tw / 2 + 2, tcy);
  }
  g.clearClipRect();
  g.drawRect(tx + 6, tcy - 9, tw - 8, 18, C_ORANGE);                       // рамка текущего значения
  g.fillTriangle(tx - 8, tcy - 5, tx - 8, tcy + 5, tx - 1, tcy, C_ORANGE);  // указатель слева
  g.setFont(&fonts::Font0);
  g.setTextColor(C_GRAY);
  g.drawString("SEC", CX - 36, tcy);
  g.setFont(nullptr);

  if (c.timeOk) {
    float secA = c.ss * 6.0f;
    float minA = c.mm * 6.0f + c.ss * 0.1f;
    float hourA = (c.hh % 12) * 30.0f + c.mm * 0.5f + c.ss / 120.0f;

    // Короткая широкая стрелка (часы).
    bandTaperHand(g, yOff, (float)CX, (float)CY, hourA, 46.0f, 4.0f, 7.0f, C_WHITE);

    // Средняя стрелка (минуты): стержень со стрелкой на конце.
    {
      float a = minA * PI / 180.0f;
      float dx = sinf(a), dy = -cosf(a), px = cosf(a), py = sinf(a);
      bandTaperHand(g, yOff, (float)CX, (float)CY, minA, 60.0f, 14.0f, 2.6f, C_WHITE);
      int tx2 = CX + (int)lroundf(dx * 78), ty2 = lcy + (int)lroundf(dy * 78);
      int bx = CX + (int)lroundf(dx * 58), by = lcy + (int)lroundf(dy * 58);
      g.fillTriangle(tx2, ty2, bx + (int)lroundf(px * 6), by + (int)lroundf(py * 6),
                     bx - (int)lroundf(px * 6), by - (int)lroundf(py * 6), C_WHITE);
    }

    // Тонкая длинная стрелка (секунды) с оранжевым кончиком и противовесом.
    {
      float a = secA * PI / 180.0f;
      float dx = sinf(a), dy = -cosf(a);
      bandTaperHand(g, yOff, (float)CX, (float)CY, secA, 99.0f, 24.0f, 1.6f, C_WHITE);
      g.drawLine(CX + (int)lroundf(dx * 84), lcy + (int)lroundf(dy * 84),
                 CX + (int)lroundf(dx * 99), lcy + (int)lroundf(dy * 99), C_ORANGE);
      g.fillCircle(CX - (int)lroundf(dx * 30), lcy - (int)lroundf(dy * 30), 4, C_WHITE);
    }
  }
  g.fillCircle(CX, lcy, 6, C_GRAY);
  g.fillCircle(CX, lcy, 2, C_BG);
}

// Бортовой хронограф в духе авиационных часов: крупные цифры и широкие метки,
// оранжевый треугольник на 12, малый циферблат 24 часов слева, окно даты справа,
// ромбовидные стрелки и центральная секундная стрелка с противовесом.
void paintChronograph(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 117, C_GRAY);
  g.drawCircle(CX, lcy, 108, C_WHITE);

  // Минутная шкала: широкие метки на 5 минут (кроме 12), тонкие на остальных.
  for (int i = 0; i < 60; ++i) {
    if (i == 0) continue;
    float a = i * 6.0f * PI / 180.0f;
    float sn = sinf(a), cs = cosf(a);
    if (i % 5 == 0) {
      for (int w = -1; w <= 1; ++w) {
        int ox = (int)lroundf(cs * w), oy = (int)lroundf(sn * w);
        g.drawLine(CX + (int)(sn * 92) + ox, lcy - (int)(cs * 92) + oy,
                   CX + (int)(sn * 106) + ox, lcy - (int)(cs * 106) + oy, C_WHITE);
      }
    } else {
      g.drawLine(CX + (int)(sn * 100), lcy - (int)(cs * 100),
                 CX + (int)(sn * 106), lcy - (int)(cs * 106), C_GRAY);
    }
  }
  // Оранжевый треугольник на 12 часах и две точки по бокам.
  g.fillTriangle(CX - 8, lcy - 106, CX + 8, lcy - 106, CX, lcy - 91, C_ORANGE);
  g.fillCircle(CX - 15, lcy - 99, 2, C_WHITE);
  g.fillCircle(CX + 15, lcy - 99, 2, C_WHITE);

  // Цифры часов 1…11.
  g.setTextDatum(textdatum_t::middle_center);
  g.setTextColor(C_WHITE);
  g.setFont(&fonts::Font2);
  for (int n = 1; n <= 11; n++) {
    float a = n * 30.0f * PI / 180.0f;
    g.drawString(String(n), CX + (int)(sinf(a) * 79), lcy - (int)(cosf(a) * 79));
  }

  // Левый малый циферблат: 24 часа.
  const int sdx = 50, sdr = 21;
  int lx = CX - sdx;
  g.drawCircle(lx, lcy, sdr, C_GRAY);
  for (int i = 0; i < 24; ++i) {
    float a = i * 15.0f * PI / 180.0f;
    int r1 = (i % 6 == 0) ? sdr - 6 : sdr - 3;
    g.drawLine(lx + (int)(sinf(a) * r1), lcy - (int)(cosf(a) * r1),
               lx + (int)(sinf(a) * (sdr - 1)), lcy - (int)(cosf(a) * (sdr - 1)),
               (i % 6 == 0) ? C_WHITE : C_GRAY);
  }
  g.setFont(&fonts::Font0);
  g.setTextColor(C_GRAY);
  g.drawString("24H", lx, lcy + 11);

  // Правый малый циферблат: число месяца.
  int rx = CX + sdx;
  g.drawCircle(rx, lcy, sdr, C_GRAY);
  g.setFont(&fonts::Font4);
  g.setTextColor(C_WHITE);
  g.drawString(c.timeOk ? String(c.mday) : String("--"), rx, lcy);

  // Надписи: сверху название, снизу день недели и месяц.
  g.setFont(&fonts::Font0);
  g.setTextColor(C_GRAY);
  g.drawString("CHRONOGRAPH", CX, lcy - 58);
  g.setFont(&fonts::lgfxJapanGothic_16);
  g.setTextColor(0xC618);
  if (c.timeOk) {
    static const char* DAYS_RU[] = {"Вс", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"};
    static const char* DAYS_EN[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* MON_RU[] = {"янв", "фев", "мар", "апр", "май", "июн", "июл", "авг", "сен", "окт", "ноя", "дек"};
    static const char* MON_EN[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char line[32];
    if (cfgLang == 1) snprintf(line, sizeof(line), "%s %s", DAYS_EN[c.wday], MON_EN[c.mon]);
    else snprintf(line, sizeof(line), "%s %s", DAYS_RU[c.wday], MON_RU[c.mon]);
    g.drawString(toUpperRu(String(line)), CX, lcy + 57);
  } else {
    g.drawString(toUpperRu(tr("Нет времени", "No time sync")), CX, lcy + 57);
  }
  g.setFont(nullptr);

  if (c.timeOk) {
    // Стрелка 24-часового циферблата.
    float a24 = (c.hh + c.mm / 60.0f) * 15.0f;
    bandTaperHand(g, yOff, (float)lx, (float)CY, a24, sdr - 5, 3.0f, 1.6f, C_WHITE);
    g.fillCircle(lx, lcy, 2, C_ORANGE);

    float secAngle = c.ss * 6.0f;
    float minAngle = c.mm * 6.0f + c.ss * 0.1f;
    float hourAngle = (c.hh % 12) * 30.0f + c.mm * 0.5f + c.ss / 120.0f;
    bandTaperHand(g, yOff, (float)CX, (float)CY, hourAngle, 50.0f, 8.0f, 5.0f, C_WHITE);
    bandTaperHand(g, yOff, (float)CX, (float)CY, minAngle, 71.0f, 10.0f, 3.6f, C_WHITE);
    // Центральная секундная стрелка с кружком-противовесом.
    bandHand(g, yOff, secAngle, 93, 22, C_ORANGE, 1);
    float sa = secAngle * PI / 180.0f;
    g.fillCircle(CX - (int)(sinf(sa) * 22), lcy + (int)(cosf(sa) * 22), 3, C_ORANGE);
  }
  g.fillCircle(CX, lcy, 5, C_ORANGE);
  g.fillCircle(CX, lcy, 2, C_BG);
}

// Глиссада ILS: перекрестие со шкалами отклонения (по 2 точки в каждую сторону),
// две иглы (курсовая и глиссадная) и точка на их пересечении. Положение точки меняется каждую секунду
// по плавной «восьмёрке», в 00 секунд она в центре. Время снизу.
void paintIls(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 117, C_GRAY);
  g.drawCircle(CX, lcy, 109, C_DARKGRN);

  g.setTextDatum(textdatum_t::middle_center);
  g.setFont(&fonts::Font2);
  g.setTextColor(C_GREEN);
  g.drawString("ILS", CX, lcy - 94);
  g.setTextColor(C_GRAY);
  g.drawString("LOC", CX, lcy - 77);
  g.drawString("GS", CX + 90, lcy);

  // Перекрестие и точки шкал.
  g.drawFastHLine(CX - 72, lcy, 145, 0x4208);
  g.drawFastVLine(CX, lcy - 72, 145, 0x4208);
  for (int i = -2; i <= 2; ++i) {
    if (i == 0) continue;
    g.fillCircle(CX + i * 28, lcy, 3, C_WHITE);
    g.fillCircle(CX, lcy + i * 28, 3, C_WHITE);
  }
  g.drawRect(CX - 6, lcy - 6, 13, 13, C_WHITE);

  if (c.timeOk) {
    // Движение включено — иглы плавно ходят по кругу за 12 с; выключено — стоят в центре.
    float a = cfgIlsMove ? (float)(c.ms % 12000UL) * (2.0f * PI / 12000.0f) : 0.0f;
    int dx = (int)lroundf(sinf(a) * 56.0f);
    int dy = (int)lroundf(sinf(2.0f * a) * 42.0f);
    g.fillRect(CX + dx - 1, lcy - 62, 3, 125, 0xF81F);    // курсовая игла
    g.fillRect(CX - 62, lcy + dy - 1, 125, 3, 0xF81F);    // глиссадная игла
    g.fillCircle(CX + dx, lcy + dy, 6, C_ORANGE);          // точка отклонения
    g.drawCircle(CX + dx, lcy + dy, 6, C_WHITE);
  }

  // Время снизу.
  g.setFont(&fonts::Font4);
  g.setTextColor(C_WHITE);
  char tb[12];
  if (c.timeOk) snprintf(tb, sizeof(tb), "%02d:%02d:%02d", c.hh, c.mm, c.ss);
  else snprintf(tb, sizeof(tb), "--:--:--");
  g.drawString(tb, CX, lcy + 80);
  g.setFont(nullptr);
}

// Транспондер: время ЧЧММ выводится как код ответчика (squawk) из четырёх цифр, подпись IDENT
// загорается через секунду, по ободу бежит оранжевая точка секунд.
void paintXpdr(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 117, C_GRAY);
  g.drawCircle(CX, lcy, 109, C_DARKGRN);
  g.drawRoundRect(CX - 82, lcy - 64, 164, 128, 12, C_GRAY);

  g.setTextDatum(textdatum_t::middle_center);
  g.setFont(&fonts::Font2);
  g.setTextColor(C_GREEN);
  g.drawString("XPDR", CX - 52, lcy - 47);
  g.setTextColor(C_CYAN);
  g.drawString("ALT", CX + 54, lcy - 47);
  g.setTextColor(C_GRAY);
  g.drawString("SQUAWK", CX, lcy + 26);

  g.setFont(&fonts::Font7);
  g.setTextColor(C_ORANGE);
  char code[8];
  if (c.timeOk) snprintf(code, sizeof(code), "%02d%02d", c.hh, c.mm);
  else snprintf(code, sizeof(code), "----");
  g.drawString(code, CX, lcy - 10);

  bool lit = c.timeOk && (c.ss % 2 == 0);
  if (lit) {
    g.fillRoundRect(CX - 36, lcy + 38, 72, 20, 5, C_ORANGE);
    g.setTextColor(C_BG);
  } else {
    g.drawRoundRect(CX - 36, lcy + 38, 72, 20, 5, C_ORANGE);
    g.setTextColor(C_ORANGE);
  }
  g.setFont(&fonts::Font2);
  g.drawString("IDENT", CX, lcy + 48);
  g.setFont(nullptr);

  if (c.timeOk) {
    float a = c.ss * 6.0f * PI / 180.0f;
    g.fillCircle(CX + (int)lroundf(sinf(a) * 113.0f), lcy - (int)lroundf(cosf(a) * 113.0f), 3, C_ORANGE);
  }
}

// TERRAIN (по эскизу «25. TERRAIN: земля близко»): профиль рельефа с оранжевым контуром и коричневой
// заливкой ползёт по нижней части круга, тусклая линия высоты самолёта, белый самолёт по центру,
// время под красной надписью TERRAIN, ниже строка AGL. Высота над землёй AGL меняется по демонстрационному
// циклу 20 с: когда она меньше 150 футов, красная надпись TERRAIN мигает (в остальное время её нет).
void paintTerrain(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const uint16_t BROWN = 0x3942;   // #3a2a10
  const uint16_t AMBER = 0xFD80;   // #ffb000
  const uint16_t DIM = 0x19E6;     // #1d3d31
  const uint16_t WHITE_ = 0xF79E;  // #f2f2f2
  const uint16_t RED_ = 0xF9C6;    // #ff3b30
  const uint16_t GREY_ = 0x6B4D;   // #6b6b6b
  const int lcy = CY - yOff;

  const uint32_t tms = cfgTerrainMove ? c.ms : 0;   // при выключенном движении рельеф и мигание стоят
  // Профиль считаем один раз на кадр (все полосы кадра имеют одинаковое c.ms): колонки через 2 пикселя.
  static int16_t topY[121];
  static uint32_t topMs = 0xFFFFFFFFUL;
  if (topMs != tms) {
    topMs = tms;
    float shift = (float)fmod((double)tms * 0.06, 216000.0);   // 60 пикселей в секунду
    for (int i = 0; i <= 120; i++) {
      float wx = i * 2 + shift;
      topY[i] = (int16_t)lroundf(170.0f - sinf(wx * 0.05f) * 14.0f - sinf(wx * 0.13f) * 6.0f);
    }
  }
  for (int i = 0; i < 120; i++) {
    g.fillRect(i * 2, topY[i] - yOff, 2, 250 - topY[i], BROWN);
  }
  for (int i = 0; i < 120; i++) {
    g.drawLine(i * 2, topY[i] - yOff, i * 2 + 2, topY[i + 1] - yOff, AMBER);
    g.drawLine(i * 2, topY[i] - yOff + 1, i * 2 + 2, topY[i + 1] - yOff + 1, AMBER);
  }

  // Линия высоты самолёта и сам самолёт.
  g.drawFastHLine(20, lcy, 200, DIM);
  g.fillTriangle(CX, lcy - 2, CX - 10, lcy + 8, CX + 10, lcy + 8, WHITE_);

  // Время.
  g.setTextDatum(textdatum_t::middle_center);
  g.setFont(&fonts::Font4);
  g.setTextSize(1.15f);
  g.setTextColor(WHITE_);
  char hm[8];
  if (c.timeOk) snprintf(hm, sizeof(hm), "%02d:%02d", c.hh, c.mm);
  else snprintf(hm, sizeof(hm), "--:--");
  g.drawString(hm, CX, lcy - 19);
  g.setTextSize(1.0f);

  // Высота над землёй: демонстрационный цикл 20 с.
  float t20 = (float)(tms % 20000UL) / 1000.0f;
  float agl = cfgTerrainMove ? 300.0f - fabsf(t20 - 10.0f) * 60.0f : 100.0f;
  if (agl < 0.0f) agl = 0.0f;
  bool nearGround = agl < 150.0f;
  g.setFont(&fonts::Font2);
  g.setTextColor(GREY_);
  char ab[16];
  snprintf(ab, sizeof(ab), "AGL %d FT", (int)lroundf(agl));
  g.drawString(ab, CX, lcy + 11);

  // Красная надпись TERRAIN мигает, пока земля близко.
  if (nearGround && ((tms / 250UL) & 1UL) == 0) {
    g.setFont(&fonts::Font4);
    g.setTextColor(RED_);
    g.drawString("TERRAIN", CX, lcy - 66);
  }
  g.setFont(nullptr);
}

// ============================================================
// Гирокомпас (стиль 6): картушка делает один оборот за 60 секунд, то есть 6° в секунду.
// Кадр собирается полосами, поэтому вращение плавное и без мигания.
// Неподвижны центр с временем и оранжевый индекс курса сверху; вращаются риски и обозначения.
// ============================================================

float gyroHeadingNow() {
  if (!cfgGyroMotion) return 0.0f;
  return (float)(millis() % 60000UL) * (360.0f / 60000.0f);
}

void paintGyro(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 116, C_GRAY);
  g.drawCircle(CX, lcy, 107, C_WHITE);
  for (int i = 0; i < 36; ++i) {
    const float a = (i * 10.0f + c.heading) * PI / 180.0f;
    const bool major = (i % 3 == 0);
    const int r1 = major ? 88 : 98;
    g.drawLine(CX + (int)(sinf(a) * r1), lcy - (int)(cosf(a) * r1),
               CX + (int)(sinf(a) * 105), lcy - (int)(cosf(a) * 105), major ? C_WHITE : C_GRAY);
  }
  // Буквы сторон света (через 90°) и числа курса (остальные кратные 30°).
  static const char* sides[4] = {"N", "E", "S", "W"};
  g.setTextDatum(textdatum_t::middle_center);
  g.setTextColor(C_WHITE, C_BG);
  for (int i = 0; i < 12; ++i) {
    const float a = (i * 30.0f + c.heading) * PI / 180.0f;
    const int x = CX + (int)(sinf(a) * 76);
    const int y = lcy - (int)(cosf(a) * 76);
    if (i % 3 == 0) {
      g.setFont(&fonts::Font2);
      g.drawString(sides[i / 3], x, y);
    } else {
      g.setFont(&fonts::Font0);
      g.drawString(String(i * 30), x, y);
    }
  }
  // Неподвижный индекс курса сверху.
  g.fillTriangle(CX - 7, lcy - 104, CX + 7, lcy - 104, CX, lcy - 90, C_ORANGE);
  // Центр: время и дата.
  char buf[16];
  if (c.timeOk) snprintf(buf, sizeof(buf), "%02d:%02d", c.hh, c.mm);
  else snprintf(buf, sizeof(buf), "--:--");
  g.setFont(&fonts::Font4);
  g.setTextColor(C_WHITE, C_BG);
  g.drawString(buf, CX, lcy - 8);
  if (c.timeOk) snprintf(buf, sizeof(buf), "%02d.%02d", c.mday, c.mon + 1);
  else snprintf(buf, sizeof(buf), "--.--");
  g.setFont(&fonts::Font2);
  g.setTextColor(C_GRAY, C_BG);
  g.drawString(buf, CX, lcy + 26);
  g.setFont(nullptr);
}

// ============================================================
// Погода в стиле приборов. Данные Open-Meteo (без ключа, CC BY 4.0), центр радара.
// ============================================================

// ---------- Погода: источники, статус запросов, данные для часов ----------
// Провайдеры: 0 — Open-Meteo (без ключа), 1 — OpenWeatherMap (ключ, бесплатный тариф),
// 2 — WeatherStack (ключ, бесплатно 100 запросов в месяц, поэтому опрос раз в 8 часов).
const char* wxProviderName(int p) {
  if (p == 3) return "NOAA METAR";
  if (p == 1) return "OpenWeatherMap";
  if (p == 2) return "WeatherStack";
  return "Open-Meteo";
}
// Единицы для вывода: внутри всё в °C и гПа, пересчёт только на экране и в статусе.
float wxTempOut(float c) { return cfgWxFahrenheit ? c * 1.8f + 32.0f : c; }
const char* wxTempUnit() { return cfgWxFahrenheit ? "F" : "C"; }
float wxPressOut(float hPa) { return cfgWxMmHg ? hPa * 0.750062f : hPa; }
const char* wxPressUnit() { return cfgWxMmHg ? "mmHg" : "hPa"; }

unsigned long wxIntervalMs(int p) {
  return p == 2 ? 8UL * 60UL * 60UL * 1000UL : 15UL * 60UL * 1000UL;
}

struct WeatherData {
  bool ok = false;            // данные получены
  float tempC = 0.0f;         // температура воздуха у земли, °C
  float windKmh = 0.0f;       // скорость ветра, км/ч
  float windFromDeg = 0.0f;   // направление ветра, откуда дует, градусы
  float qnhHpa = 0.0f;        // давление, приведённое к уровню моря, гПа
  float humidity = 0.0f;      // относительная влажность, %
  float precipMm = 0.0f;      // осадки за последний час, мм
  float cloudPct = 0.0f;      // облачность, %
  int code = -1;              // условный код погоды (METAR-подобный, см. wxCodeText)
};
WeatherData wxData;
unsigned long wxNextFetchAt = 0;                 // когда запрашивать снова (millis)
const unsigned long WX_RETRY_MS = 60UL * 1000UL;             // повтор после сетевой ошибки
const unsigned long WX_AUTH_RETRY_MS = 10UL * 60UL * 1000UL; // повтор после ошибки ключа/провайдера

// Состояние запросов для страницы «Источники»: 0 — не запрашивали, 1 — нет Wi-Fi, 2 — нет соединения,
// 3 — ошибка HTTP, 4 — неверный ответ, 5 — данные получены, 6 — нет ключа API, 7 — ошибка провайдера.
int wxState = 0;
int wxHttpCode = 0;
String wxDetail;                // подробность последней ошибки
unsigned long wxAttemptAt = 0;  // millis() последней попытки
unsigned long wxOkAt = 0;       // millis() последнего успешного ответа

// Условный код облачности и осадков: осадки → RA, иначе CLR/FEW/SCT/OVC по доле облаков.
int wxSkyCode(float cloudPct, float precipMm) {
  if (precipMm >= 0.1f) return 61;
  if (cloudPct < 13.0f) return 0;
  if (cloudPct < 38.0f) return 1;
  if (cloudPct < 63.0f) return 2;
  return 3;
}

// Текст для HTML: убираем символы, которые ломают страницу.
String wxSafe(String s) {
  for (size_t i = 0; i < s.length(); ++i) {
    const char c = s[i];
    if (c == '<' || c == '>' || c == '&' || c == '"' || c == '\n' || c == '\r') s.setCharAt(i, '_');
  }
  return s.substring(0, 160);
}

void wxFinish(float t, float windKmh, float wdir, float qnh, float hum, float precip, float cloud) {
  wxData.tempC = t;
  wxData.windKmh = windKmh;
  wxData.windFromDeg = wdir;
  wxData.qnhHpa = qnh;
  wxData.humidity = hum;
  wxData.precipMm = precip;
  wxData.cloudPct = cloud;
  wxData.code = wxSkyCode(cloud, precip);
  wxData.ok = true;
  wxState = 5;
  wxDetail = "";
  wxOkAt = millis();
  wxNextFetchAt = millis() + wxIntervalMs(cfgWxProvider);
}

void wxFail(int st, const String& detail, unsigned long retryMs) {
  wxState = st;
  wxDetail = wxSafe(detail);
  wxNextFetchAt = millis() + retryMs;
}

// Карточка статуса погоды на странице «Источники».
String makeWeatherStatusCard() {
  String h = "<div class=\"card\"><h2>" + tr("Погода для часов", "Weather for the clock") + "</h2>";
  h += "<p class=\"small\">" + tr("Источник: ", "Source: ") + String(wxProviderName(cfgWxProvider)) + "</p>";
  String status;
  switch (wxState) {
    case 1: status = tr("нет Wi-Fi", "no Wi-Fi"); break;
    case 2: status = tr("не удалось открыть соединение", "could not open connection"); break;
    case 3:
      if (wxHttpCode < 0) status = tr("ошибка соединения, код ", "connection error, code ") + String(wxHttpCode);
      else status = tr("ошибка сервера, HTTP ", "server error, HTTP ") + String(wxHttpCode);
      break;
    case 4: status = tr("неверный ответ", "invalid response"); break;
    case 5: status = tr("данные получены", "data received"); break;
    case 6: status = tr("нет API-ключа: введите его в настройках источников погоды", "no API key: enter it in the weather source settings"); break;
    case 7: status = tr("ошибка провайдера", "provider error"); break;
    case 8: status = tr("выберите аэропорт на главной странице", "choose an airport on the main page"); break;
    default: status = tr("запроса ещё не было", "no request yet"); break;
  }
  h += "<p><b>" + tr("Статус: ", "Status: ") + status;
  if (wxDetail.length()) h += " (" + wxDetail + ")";
  h += "</b></p>";
  if (wxState != 0) {
    h += "<p class=\"small\">" + tr("Последняя попытка: ", "Last attempt: ") + String((millis() - wxAttemptAt) / 1000) + " " + tr("с назад", "s ago") + "</p>";
  }
  if (wxOkAt != 0) {
    h += "<p class=\"small\">" + tr("Последний успешный ответ: ", "Last successful response: ") + String((millis() - wxOkAt) / 1000) + " " + tr("с назад", "s ago") + "</p>";
  }
  if (wxData.ok) {
    h += "<p class=\"small\">" + tr("Температура: ", "Temperature: ") + String(wxTempOut(wxData.tempC), 1) + " " + wxTempUnit() + ", " +
         tr("влажность: ", "humidity: ") + String((int)lroundf(wxData.humidity)) + " %, " +
         tr("осадки: ", "precipitation: ") + String(wxData.precipMm, 1) + " " + tr("мм", "mm") + ", " +
         tr("облачность: ", "cloud cover: ") + String((int)lroundf(wxData.cloudPct)) + " %<br>" +
         tr("ветер: ", "wind: ") + String((int)lroundf(wxData.windKmh)) + " " + tr("км/ч", "km/h") + " / " +
         String((int)lroundf(wxData.windFromDeg)) + "°, QNH: " + String((int)lroundf(wxPressOut(wxData.qnhHpa))) + " " + wxPressUnit() + "</p>";
  }
  if ((long)(wxNextFetchAt - millis()) > 0) {
    h += "<p class=\"small\">" + tr("Следующая попытка через ", "Next attempt in ") + String((long)(wxNextFetchAt - millis()) / 1000) + " " + tr("с", "s") + "</p>";
  }
  h += "<p class=\"small\">" + tr("Запрос идёт только когда часы работают и выбран стиль погоды (12, 13 или 14).",
                                "The request runs only while the clock is shown and a weather style (12, 13 or 14) is selected.") + "</p>";
  h += "<a class=\"btn\" href=\"/sources\">" + tr("Обновить", "Refresh") + "</a></div>";
  return h;
}

// NOAA METAR: ICAO-код аэропорта по IATA-коду из списка аэропортов. Коды проверяйте по справочнику.
struct IataIcao { const char* iata; const char* icao; };
const IataIcao IATA_TO_ICAO[] = {
  {"ABA","UNAA"}, {"ADD","HAAB"}, {"AER","URSS"}, {"AKL","NZAA"}, {"AMS","EHAM"}, {"AMV","ULDD"},
  {"ARH","ULAA"}, {"ARN","ESSA"}, {"ASF","URWA"}, {"ATH","LGAV"}, {"ATL","KATL"}, {"AUH","OMAA"},
  {"BAX","UNBB"}, {"BCN","LEBL"}, {"BER","EDDB"}, {"BKK","VTBS"}, {"BOG","SKBO"}, {"BOM","VABB"},
  {"BQS","UHBB"}, {"BRU","EBBR"}, {"BSB","SBBR"}, {"BSZ","UCFM"}, {"BTK","UIBB"}, {"BUD","LHBP"},
  {"BVJ","USDB"}, {"BWO","UWSB"}, {"CAI","HECA"}, {"CAN","ZGGG"}, {"CBR","YSCB"}, {"CDG","LFPG"},
  {"CEE","ULWC"}, {"CEK","USCC"}, {"CGK","WIII"}, {"CKH","UESO"}, {"CLT","KCLT"}, {"CMN","GMMN"},
  {"CPH","EKCH"}, {"CSY","UWKS"}, {"CTU","ZUUU"}, {"CYX","UESS"}, {"DEL","VIDP"}, {"DEN","KDEN"},
  {"DFW","KDFW"}, {"DME","UUDD"}, {"DOH","OTHH"}, {"DXB","OMDB"}, {"DYR","UHMA"}, {"EIE","UNII"},
  {"ESB","LTAC"}, {"ESL","URWI"}, {"EVN","UDYZ"}, {"EYK","USHQ"}, {"EZE","SAEZ"}, {"FCO","LIRF"},
  {"FRA","EDDF"}, {"GDX","UHMM"}, {"GDZ","URKG"}, {"GOJ","UWGG"}, {"GRU","SBGR"}, {"GRV","URMG"},
  {"GSV","UWSG"}, {"GYD","UBBB"}, {"HAN","VVNB"}, {"HEL","EFHK"}, {"HKG","VHHH"}, {"HMA","USHH"},
  {"HND","RJTT"}, {"HTA","UIAA"}, {"HTG","UOHH"}, {"IAA","UOII"}, {"IAD","KIAD"}, {"IAH","KIAH"},
  {"IAR","UUDL"}, {"ICN","RKSI"}, {"IGT","URMS"}, {"IJK","USII"}, {"IKG","UCFK"}, {"IKS","UEST"},
  {"IKT","UIII"}, {"IKU","UCFL"}, {"IST","LTFM"}, {"IWA","UUBI"}, {"JED","OEJN"}, {"JFK","KJFK"},
  {"JNB","FAOR"}, {"KCY","UNKM"}, {"KEJ","UNEE"}, {"KGD","UMKK"}, {"KGP","USRK"}, {"KHV","UHHH"},
  {"KJA","UNKL"}, {"KMW","UUBA"}, {"KPW","UHMK"}, {"KRO","USUU"}, {"KRR","URKK"}, {"KSZ","ULKK"},
  {"KUF","UWWW"}, {"KUL","WMKK"}, {"KVX","USKK"}, {"KXK","UHKK"}, {"KYZ","UNKY"}, {"KZN","UWKD"},
  {"LAS","KLAS"}, {"LAX","KLAX"}, {"LED","ULLI"}, {"LHR","EGLL"}, {"LIM","SPJC"}, {"LIS","LPPT"},
  {"MAD","LEMD"}, {"MCX","URML"}, {"MEL","YMML"}, {"MEX","MMMX"}, {"MIA","KMIA"}, {"MJZ","UERR"},
  {"MMK","ULMM"}, {"MNL","RPLL"}, {"MQF","USCM"}, {"MQJ","UEMA"}, {"MRV","URMM"}, {"MUC","EDDM"},
  {"MXP","LIMC"}, {"NAL","URMN"}, {"NBC","UWKE"}, {"NBO","HKJK"}, {"NER","UELL"}, {"NJC","USNN"},
  {"NLI","UHNN"}, {"NNM","ULAM"}, {"NOJ","USRO"}, {"NOZ","UNWW"}, {"NQZ","UACC"}, {"NRT","RJAA"},
  {"NSK","UOOO"}, {"NUX","USMU"}, {"NYA","USHN"}, {"NYM","USMM"}, {"OGZ","URMO"}, {"OHO","UHOO"},
  {"OLZ","UEMO"}, {"OMS","UNOO"}, {"ORD","KORD"}, {"ORY","LFPO"}, {"OSL","ENGM"}, {"OSS","UCFO"},
  {"OSW","UWOR"}, {"OVB","UNNT"}, {"OVS","USHS"}, {"PEE","USPP"}, {"PEK","ZBAA"}, {"PES","ULPB"},
  {"PEX","UUYP"}, {"PEZ","UWPP"}, {"PHX","KPHX"}, {"PKC","UHPP"}, {"PKV","ULOO"}, {"PRG","LKPR"},
  {"PVG","ZSPD"}, {"PWE","UHMP"}, {"PYJ","UERP"}, {"RBA","GMRN"}, {"REN","UWOO"}, {"RMZ","USTJ"},
  {"ROV","URRP"}, {"RUH","OERK"}, {"SBT","USDA"}, {"SCL","SCEL"}, {"SCW","UUYY"}, {"SEA","KSEA"},
  {"SEK","UESK"}, {"SFO","KSFO"}, {"SGC","USRR"}, {"SIN","WSSS"}, {"SKX","UWPS"}, {"SLY","USDD"},
  {"STW","URMT"}, {"SVO","UUEE"}, {"SVX","USSS"}, {"SYD","YSSY"}, {"SYS","UERS"}, {"SZX","ZGSZ"},
  {"TAS","UTTT"}, {"TBS","UGTB"}, {"TJM","USTR"}, {"TLV","LLBG"}, {"TOF","UNTT"}, {"TPE","RCTP"},
  {"UCT","UUYH"}, {"UFA","UWUU"}, {"UKX","UITT"}, {"ULK","UERL"}, {"ULV","UWLL"}, {"ULY","UWLW"},
  {"URJ","USHU"}, {"USK","UUYS"}, {"USR","UEMT"}, {"UUA","UWKB"}, {"UUD","UIUU"}, {"UUS","UHSS"},
  {"VAQ","UNIW"}, {"VEO","UNIS"}, {"VIE","LOWW"}, {"VKO","UUWW"}, {"VKT","UUYW"}, {"VOG","URWW"},
  {"VOZ","UUOO"}, {"VUS","ULWU"}, {"VVO","UHWW"}, {"VYI","UENW"}, {"WAW","EPWA"}, {"WLG","NZWN"},
  {"YKS","UEEE"}, {"YOW","CYOW"}, {"YYZ","CYYZ"}, {"ZIA","UUBW"}, {"ZIX","UEVV"}, {"ZKP","UESU"},
  {"ZRH","LSZH"}
};
String icaoOfIata(const String& iata) {
  for (size_t i = 0; i < sizeof(IATA_TO_ICAO) / sizeof(IATA_TO_ICAO[0]); i++) {
    if (iata == IATA_TO_ICAO[i].iata) return String(IATA_TO_ICAO[i].icao);
  }
  return String();
}
// Влажность по температуре и точке росы (формула Магнуса).
float wxRhFromTd(float t, float td) {
  const float es = expf(17.625f * t / (243.04f + t));
  const float e = expf(17.625f * td / (243.04f + td));
  const float rh = 100.0f * e / es;
  return rh > 100.0f ? 100.0f : (rh < 0.0f ? 0.0f : rh);
}
// Облачность METAR-слоя в процентах.
float wxCloudPct(const char* cover) {
  if (!strcmp(cover, "FEW")) return 25.0f;
  if (!strcmp(cover, "SCT")) return 40.0f;
  if (!strcmp(cover, "BKN")) return 75.0f;
  if (!strcmp(cover, "OVC") || !strcmp(cover, "VV")) return 100.0f;
  return 0.0f;
}

// Запрос погоды выбранным провайдером. Возвращает true, если данные получены.
bool fetchWeather() {
  const int p = cfgWxProvider;
  wxAttemptAt = millis();
  if (WiFi.status() != WL_CONNECTED) {
    wxFail(1, "", WX_RETRY_MS);
    return false;
  }
  String metarIcao;
  if (p == 3) {
    metarIcao = icaoOfIata(cfgAirportCode);
    if (metarIcao.length() == 0) { wxFail(8, cfgAirportCode, WX_AUTH_RETRY_MS); return false; }
  }
  char url[400];
  if (p == 0) {
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,wind_speed_10m,wind_direction_10m,pressure_msl,precipitation,cloud_cover"
             "&wind_speed_unit=kmh",
             cfgCenterLat, cfgCenterLon);
  } else if (p == 1) {
    if (cfgWxKeyOwm.length() == 0) { wxFail(6, "", WX_AUTH_RETRY_MS); return false; }
    snprintf(url, sizeof(url),
             "https://api.openweathermap.org/data/2.5/weather?lat=%.4f&lon=%.4f&units=metric&appid=%s",
             cfgCenterLat, cfgCenterLon, cfgWxKeyOwm.c_str());
  } else if (p == 3) {
    snprintf(url, sizeof(url), "https://aviationweather.gov/api/data/metar?ids=%s&format=json", metarIcao.c_str());
  } else {
    if (cfgWxKeyWs.length() == 0) { wxFail(6, "", WX_AUTH_RETRY_MS); return false; }
    snprintf(url, sizeof(url),
             "https://api.weatherstack.com/current?access_key=%s&query=%.4f,%.4f&units=m",
             cfgWxKeyWs.c_str(), cfgCenterLat, cfgCenterLon);
  }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient https;
  if (!https.begin(client, url)) {
    wxFail(2, "", p == 2 ? wxIntervalMs(p) : WX_RETRY_MS);
    return false;
  }
  https.setTimeout(8000);
  // Тело ответа короткое: читаем целиком, чтобы разобрать и показать сообщение провайдера.
  String body;
  const int httpCode = netRequest(https, false, String(), &body);
  wxHttpCode = httpCode;
  https.end();
  if (httpCode < 0) {
    wxFail(3, "", p == 2 ? wxIntervalMs(p) : WX_RETRY_MS);
    Serial.printf("Погода: ошибка соединения, код %d\n", httpCode);
    return false;
  }

  JsonDocument doc;
  const DeserializationError perr = deserializeJson(doc, body);
  if (httpCode != 200) {
    String msg;
    if (!perr) msg = String(doc["message"] | "");
    if (!perr && msg.length() == 0) msg = String(doc["error"]["info"] | "");
    const bool authErr = (httpCode == 401 || httpCode == 403);
    wxFail(authErr ? 7 : 3, msg.length() ? msg : String("HTTP ") + String(httpCode), (authErr || p == 2) ? WX_AUTH_RETRY_MS : WX_RETRY_MS);
    if (p == 2) wxNextFetchAt = millis() + wxIntervalMs(p);
    Serial.printf("Погода: HTTP %d %s\n", httpCode, wxDetail.c_str());
    return false;
  }
  if (perr) {
    String d = String(perr.c_str()) + ", heap " + String((unsigned long)ESP.getFreeHeap());
    wxFail(4, d, WX_RETRY_MS);
    Serial.printf("Погода: неверный ответ (%s)\n", d.c_str());
    Serial.println(body.substring(0, 300));
    return false;
  }

  if (p == 3) {
    if (!doc.is<JsonArray>() || doc.as<JsonArray>().size() == 0) {
      wxFail(4, "no METAR for " + metarIcao, WX_RETRY_MS);
      return false;
    }
    JsonObject m = doc[0].as<JsonObject>();
    const float tC = m["temp"] | 0.0f;
    const float dewC = m["dewp"] | tC;
    const float windKmh = (m["wspd"] | 0.0f) * 1.852f;   // узлы → км/ч
    const float windDir = m["wdir"] | 0.0f;
    const float qnh = m["altim"] | 1013.25f;             // гПа
    float cloud = 0.0f;
    JsonArray layers = m["clouds"].as<JsonArray>();
    for (JsonVariant layer : layers) {
      const char* cover = layer["cover"] | "";
      const float pct = wxCloudPct(cover);
      if (pct > cloud) cloud = pct;
    }
    // Количество осадков в METAR не указывается, поэтому 0 мм; код погоды по облачности.
    wxFinish(tC, windKmh, windDir, qnh, wxRhFromTd(tC, dewC), 0.0f, cloud);
  } else if (p == 0) {
    JsonObject cur = doc["current"];
    if (cur.isNull()) {
      wxFail(4, "no current block: " + wxSafe(body.substring(0, 120)), WX_RETRY_MS);
      return false;
    }
    wxFinish(cur["temperature_2m"] | 0.0f, cur["wind_speed_10m"] | 0.0f, cur["wind_direction_10m"] | 0.0f,
             cur["pressure_msl"] | 0.0f, cur["relative_humidity_2m"] | 0.0f, cur["precipitation"] | 0.0f,
             cur["cloud_cover"] | 0.0f);
  } else if (p == 1) {
    JsonObject mainO = doc["main"];
    JsonObject windO = doc["wind"];
    if (mainO.isNull() || windO.isNull()) {
      wxFail(4, "no main/wind block", WX_RETRY_MS);
      return false;
    }
    float press = mainO["pressure"] | 0.0f;
    const float seaLevel = mainO["sea_level"] | 0.0f;
    if (seaLevel > 0.0f) press = seaLevel;
    JsonObject rain = doc["rain"];
    JsonObject snow = doc["snow"];
    const float precip = (rain["1h"] | 0.0f) + (snow["1h"] | 0.0f);
    // units=metric: ветер в м/с → км/ч.
    wxFinish(mainO["temp"] | 0.0f, (windO["speed"] | 0.0f) * 3.6f, windO["deg"] | 0.0f, press,
             mainO["humidity"] | 0.0f, precip, doc["clouds"]["all"] | 0.0f);
  } else {
    const bool okFlag = doc["success"] | true;
    if (!okFlag) {
      wxFail(7, String(doc["error"]["info"] | "provider error"), WX_AUTH_RETRY_MS);
      wxNextFetchAt = millis() + wxIntervalMs(p);
      return false;
    }
    JsonObject cur = doc["current"];
    if (cur.isNull()) {
      wxFail(4, "no current block", WX_RETRY_MS);
      return false;
    }
    wxFinish(cur["temperature"] | 0.0f, cur["wind_speed"] | 0.0f, cur["wind_degree"] | 0.0f,
             cur["pressure"] | 0.0f, cur["humidity"] | 0.0f, cur["precip"] | 0.0f, cur["cloudcover"] | 0.0f);
  }
  Serial.printf("Погода (%s): %.1f C, ветер %.0f км/ч\n", wxProviderName(p), wxData.tempC, wxData.windKmh);
  return true;
}

// Страница «Настройка источников погоды» (/weather): выбор провайдера, ключи API, ссылки на регистрацию и документацию.
String makeWeatherPage(bool stream = false) {
  String h = "<!doctype html><html lang=\"" + String(cfgLang == 1 ? "en" : "ru") +
             "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
             "<title>Flight Radar-D &amp; Clock — " + tr("погода", "weather") + "</title>";
  h += R"CSS(<style>
:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}
main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;margin:4px 0 8px}
.card{background:#0d1f19;border:1px solid #1d3d31;border-radius:12px;padding:14px;margin:12px 0}
label{display:block;margin:10px 0 4px}input,select{width:100%;padding:8px;background:#071510;color:#e5fff5;border:1px solid #2a5a48;border-radius:6px}
.small{font-size:13px;color:#9fd8bf}a{color:#65ffb4}.btn{display:inline-block;padding:9px 14px;background:#1d5c45;color:#e5fff5;border-radius:8px;text-decoration:none;margin:4px 4px 4px 0}
button{padding:10px 16px;background:#2fa173;color:#07120f;border:0;border-radius:8px;font-weight:bold;margin-top:12px}
table{width:100%;border-collapse:collapse;font-size:14px}td{border-bottom:1px solid #1d3d31;padding:8px 4px;vertical-align:top}
</style></head><body><main>)CSS";
  h += "<a class=\"btn\" href=\"/sources\">" + tr("← Источники", "← Sources") + "</a>";
  h += "<h1>" + tr("Источники погоды", "Weather sources") + "</h1>";
  h += "<p class=\"small\">" + tr("Погода нужна стилям часов 12 (ветер), 13 (метео) и 14 (метеостанция). Выберите источник и при необходимости введите ключ API. Ключи хранятся в устройстве и не попадают в резервную копию.",
                                "Weather is used by clock styles 12 (wind), 13 (METAR) and 14 (weather station). Choose a source and enter an API key if needed. Keys are stored on the device and are not included in backups.") + "</p>";

  flushPart(h, stream);
  h += "<form method=\"POST\" action=\"/weathersave\"><div class=\"card\"><h2>" + tr("Выбранный источник", "Selected source") + "</h2>";
  h += "<label>" + tr("Использовать для часов", "Use for the clock") + "</label><select name=\"prov\">";
  h += "<option value=\"0\"" + String(cfgWxProvider == 0 ? " selected" : "") + ">Open-Meteo — " + tr("без ключа", "no key") + "</option>";
  h += "<option value=\"1\"" + String(cfgWxProvider == 1 ? " selected" : "") + ">OpenWeatherMap — " + tr("нужен ключ", "key required") + "</option>";
  h += "<option value=\"2\"" + String(cfgWxProvider == 2 ? " selected" : "") + ">WeatherStack — " + tr("нужен ключ, 100 запросов в месяц", "key required, 100 requests per month") + "</option>";
  h += "<option value=\"3\"" + String(cfgWxProvider == 3 ? " selected" : "") + ">NOAA METAR — " + tr("без ключа, аэропорт с главной страницы", "no key, airport from the main page") + "</option>";
  h += "</select>";
  h += "<label>" + tr("Единицы температуры", "Temperature units") + "</label><select name=\"tempu\">"
       "<option value=\"0\"" + String(!cfgWxFahrenheit ? " selected" : "") + ">°C</option>"
       "<option value=\"1\"" + String(cfgWxFahrenheit ? " selected" : "") + ">°F</option></select>";
  h += "<label>" + tr("Единицы давления", "Pressure units") + "</label><select name=\"pressu\">"
       "<option value=\"0\"" + String(!cfgWxMmHg ? " selected" : "") + ">" + tr("гПа", "hPa") + "</option>"
       "<option value=\"1\"" + String(cfgWxMmHg ? " selected" : "") + ">" + tr("мм рт. ст.", "mmHg") + "</option></select>";
  h += "<label>" + tr("Ключ OpenWeatherMap", "OpenWeatherMap key") + "</label>";
  h += "<input name=\"owmkey\" type=\"password\" autocomplete=\"off\" placeholder=\"" + String(cfgWxKeyOwm.length() ? tr("сохранён, оставьте пустым", "saved, leave empty to keep") : tr("вставьте ключ", "paste key")) + "\">";
  h += "<label>" + tr("Ключ WeatherStack", "WeatherStack key") + "</label>";
  h += "<input name=\"wskey\" type=\"password\" autocomplete=\"off\" placeholder=\"" + String(cfgWxKeyWs.length() ? tr("сохранён, оставьте пустым", "saved, leave empty to keep") : tr("вставьте ключ", "paste key")) + "\">";
  h += "<button type=\"submit\">" + tr("Сохранить", "Save") + "</button></div></form>";

  flushPart(h, stream);
  h += "<div class=\"card\"><h2>" + tr("Как получить ключ и что доступно", "How to get a key and what is available") + "</h2><table>";
  h += "<tr><td><b>Open-Meteo</b><br><span class=\"small\">" + tr("Ключ не нужен. Температура, влажность, осадки, облачность, ветер, давление.", "No key needed. Temperature, humidity, precipitation, cloud cover, wind, pressure.") + "</span></td>"
       "<td><a href=\"https://open-meteo.com/en/docs\" target=\"_blank\" rel=\"noopener\">" + tr("документация", "docs") + "</a></td></tr>";
  h += "<tr><td><b>OpenWeatherMap</b><br><span class=\"small\">" + tr("Бесплатный тариф: текущая погода, до 60 запросов в минуту и 1 000 000 в месяц. Регистрация, затем ключ придёт на почту. Карта не нужна.", "Free plan: current weather, up to 60 requests per minute and 1,000,000 per month. Register, then the key is sent by email. No card needed.") + "</span></td>"
       "<td><a href=\"https://openweathermap.org/api\" target=\"_blank\" rel=\"noopener\">" + tr("описание API", "API info") + "</a><br><a href=\"https://home.openweathermap.org/api_keys\" target=\"_blank\" rel=\"noopener\">" + tr("ключи", "keys") + "</a></td></tr>";
  h += "<tr><td><b>WeatherStack</b><br><span class=\"small\">" + tr("Бесплатно: 100 запросов в месяц, HTTPS. Поэтому прошивка обновляет погоду раз в 8 часов.", "Free: 100 requests per month, HTTPS. The firmware therefore refreshes weather every 8 hours.") + "</span></td>"
       "<td><a href=\"https://weatherstack.com/documentation\" target=\"_blank\" rel=\"noopener\">" + tr("документация", "docs") + "</a><br><a href=\"https://weatherstack.com/pricing\" target=\"_blank\" rel=\"noopener\">" + tr("тарифы", "pricing") + "</a></td></tr>";
  h += "<tr><td><b>NOAA METAR</b><br><span class=\"small\">" + tr("Погода выбранного аэропорта по METAR. Ключ не нужен. Нужен аэропорт на главной странице. Осадки без количества показываются как 0 мм.", "Weather of the selected airport from METAR. No key needed. An airport must be chosen on the main page. Precipitation without an amount is shown as 0 mm.") + "</span></td>"
       "<td><a href=\"https://aviationweather.gov/data/api/\" target=\"_blank\" rel=\"noopener\">" + tr("документация", "docs") + "</a></td></tr>";
  h += "</table></div></main></body></html>";
  if (stream) { flushPart(h, true); return String(); }
  return h;
}

void handleWeatherPage() { sendPageStreamed([]() { makeWeatherPage(true); }); }

void handleWeatherSave() {
  int p = server.arg("prov").toInt();
  if (p < 0 || p >= WX_PROVIDER_COUNT) p = 0;
  const bool fahr = server.arg("tempu") == "1";
  const bool mmhg = server.arg("pressu") == "1";
  String owm = server.arg("owmkey");
  owm.trim();
  String ws = server.arg("wskey");
  ws.trim();
  preferences.begin("deskradar", false);
  preferences.putInt("wxprov", p);
  preferences.putInt("wxtemp", fahr ? 1 : 0);
  preferences.putInt("wxpress", mmhg ? 1 : 0);
  if (owm.length()) { preferences.putString("wxowm", owm); cfgWxKeyOwm = owm; }
  if (ws.length()) { preferences.putString("wxws", ws); cfgWxKeyWs = ws; }
  preferences.end();
  cfgWxProvider = p;
  cfgWxFahrenheit = fahr;
  cfgWxMmHg = mmhg;
  wxData.ok = false;
  wxState = 0;
  wxDetail = "";
  wxNextFetchAt = 0;   // новый провайдер запрашиваем сразу
  server.sendHeader("Location", "/weather");
  server.send(303, "text/plain; charset=utf-8", "");
}

// Встроенная инструкция (/instruction) на русском языке. Текст хранится во flash.
static const char INSTRUCTION_RU[] = R"HTML(
<div class="cover">
<h1>Flight Radar-D &amp; Clock</h1>
<p class="sub">Подробная инструкция: прибор, веб-интерфейс и регистрация API-ключей</p>
<p>Прибор на ESP32-C3 с круглым экраном 240×240 показывает самолёты поблизости на радаре и работает как набор авиационных часов с погодой. Всё настраивается через браузер телефона или компьютера.</p>
<div class="box"><b>Что здесь есть:</b> подключение к Wi-Fi, радар, часы и приборы, источники данных, погода, регистрация и ключи API, резервные копии, решение проблем. Описание самой прошивки в этой инструкции не приводится.</div>
</div>

<h2>Содержание</h2>
<ol class="toc">
<li>Что понадобится</li>
<li>Включение и подключение к Wi-Fi</li>
<li>Кнопка прибора</li>
<li>Главная страница настроек</li>
<li>Радар: масштабы, самолёты, подписи, поиск</li>
<li>Самолёты поблизости</li>
<li>Источники данных</li>
<li>Погода</li>
<li>Регистрация и API-ключи</li>
<li>Часы и приборы</li>
<li>Время и синхронизация</li>
<li>Сеть и IP-адрес</li>
<li>Конфигурация: резервная копия, восстановление, сброс</li>
<li>Безопасность</li>
<li>Если что-то не работает</li>
<li>Краткое руководство на английском</li>
<li>Дополнение</li>
</ol>

<h2>1. Что понадобится</h2>
<ul>
<li>Сам прибор с кабелем питания USB.</li>
<li>Домашняя сеть Wi-Fi <b>2,4 ГГц</b>. Сеть 5 ГГц прибор не видит.</li>
<li>Телефон или компьютер с браузером для настройки.</li>
<li>Для части источников данных — учётные записи и ключи (см. раздел 9). Без них радар и часы работают, но часть данных может быть недоступна.</li>
</ul>

<h2>2. Включение и подключение к Wi-Fi</h2>
<h3>2.1. Первое включение без домашней сети</h3>
<ol>
<li>Включите прибор в розетку через USB.</li>
<li>Если домашний Wi-Fi не настроен или не подключается, прибор создаёт собственную точку доступа <b>RADAR</b>.</li>
<li>На телефоне или компьютере откройте список сетей Wi-Fi и подключитесь к <b>RADAR</b>. Пароль точки указан на главной странице настроек, по умолчанию это <b>11223344</b>.</li>
<li>Откройте в браузере адрес <b>http://192.168.4.1</b>.</li>
<li>Выберите свою домашнюю сеть из списка («Поиск сетей») или введите её имя вручную, введите пароль и нажмите «Сохранить».</li>
<li>Прибор перезагрузится и подключится к домашней сети.</li>
</ol>
<div class="warn">Если система сообщает, что в сети <b>RADAR</b> нет интернета, выберите «остаться подключённым». Сам прибор интернет не требует, его настройки открываются по локальному адресу.</div>

<h3>2.2. Стартовый экран</h3>
<table>
<tr><th>Ситуация</th><th>Что показывает прибор</th></tr>
<tr><td>Домашний Wi-Fi подключён</td><td>Надпись «ВАША СЕТЬ» / “YOUR NETWORK”, имя сети (SSID), IP-адрес и адрес веб-интерфейса вида <code>http://192.168.x.x</code>. Экран показывается 10 секунд, затем открывается радар или часы — в зависимости от настроек.</td></tr>
<tr><td>Домашний Wi-Fi не подключён</td><td>Надписи «ДОМАШНИЙ WI-FI НЕ ПОДКЛЮЧЕН» / «ПОДКЛЮЧИТЕСЬ К RADAR», имя сети <b>RADAR</b> и адрес <code>HTTP://192.168.4.1</code>. Экран держится до 5 минут или до нажатия кнопки, затем прибор переходит к часам. Точка <b>RADAR</b> и веб-сервер продолжают работать.</td></tr>
</table>
<p>Адрес в домашней сети может измениться после перезагрузки роутера. Актуальный адрес всегда виден на стартовом экране и вверху главной страницы.</p>

<h3>2.3. Аварийная точка RADAR</h3>
<p>Если домашняя сеть подключена, точка <b>RADAR</b> работает 10 минут после запуска и затем отключается. Так она не открывает доступ к прибору постоянно. Если домашней сети нет, точка остаётся включённой, пока вы не подключитесь к ней или не настроите Wi-Fi.</p>

<h2>3. Кнопка прибора</h2>
<table>
<tr><th>Действие</th><th>Результат</th></tr>
<tr><td>Короткое нажатие</td><td>На радаре — следующий масштаб. В часах — следующий стиль. В режиме циклического показа масштабы переключаются сами.</td></tr>
<tr><td>Удержание около 3 секунд</td><td>Переключение между радаром и часами.</td></tr>
</table>
<p>Длинное нажатие распознаётся по времени удержания в момент отпускания, поэтому работает даже тогда, когда прибор занят запросом данных.</p>

<h2>4. Главная страница настроек</h2>
<p>Откройте адрес прибора в браузере. Вверху страницы показаны режим сети и IP-адрес, есть переключатель языка RU / EN.</p>
<table>
<tr><th>Блок</th><th>Что настраивается</th></tr>
<tr><td>Аварийная точка RADAR</td><td>Имя точки, пароль, адрес и срок работы (10 минут при подключённой домашней сети).</td></tr>
<tr><td>Wi-Fi</td><td>Имя домашней сети и пароль. Поле пароля при сохранении можно оставить пустым, тогда останется текущий.</td></tr>
<tr><td>Радар: столица и аэропорт</td><td>Список из 189 аэропортов (см. ниже). Выбор заполняет город, координаты и код аэропорта.</td></tr>
<tr><td>Название города на экране</td><td>До 24 символов, выводится на радаре и в часах.</td></tr>
<tr><td>Координаты центра</td><td>Широта и долгота. Можно ввести вручную, если нужной точки нет в списке.</td></tr>
<tr><td>Единицы масштаба</td><td>Километры или мили.</td></tr>
<tr><td>Свой масштаб</td><td>Любое значение от 0,1 до 926 км (500 NM). Пусто — выбрать масштаб из списка.</td></tr>
<tr><td>Масштаб при запуске</td><td>Какой масштаб показывать после включения.</td></tr>
</table>
<h3>Список аэропортов</h3>
<p>Список содержит 189 аэропортов. Сначала идут 125 российских аэропортов по алфавиту названий городов (номера 1–125), затем 64 иностранных — 4 кыргызских и 60 мировых хабов — тоже по алфавиту (номера 126–189). Номера видны в списке. Полный список с кодами IATA и ICAO и координатами можно найти в файле <b>AIRPORTS_LIST</b>, который поставляется с прошивкой.</p>
<div class="box">Выбранный аэропорт задаёт центр радара и метеостанцию NOAA METAR. Для погоды NOAA нужен именно аэропорт из списка, а не произвольные координаты.</div>

<h3>Примеры: главная страница</h3><div class="figs"><figure><div class="mock"><div class="bar">Flight Radar-D &amp; Clock <span>RU | EN</span></div><div class="body">
<div class="small">Режим сети: DHCP · IP 192.168.1.50</div>
<div class="card"><h4>Радар</h4>
<div class="lbl">Столица и аэропорт</div><div class="inp">Москва — Шереметьево (SVO)</div>
<div class="lbl">Название города на экране</div><div class="inp">Москва</div>
<div class="lbl">Широта центра</div><div class="inp">55.972600</div>
<div class="lbl">Долгота центра</div><div class="inp">37.414600</div>
<div class="lbl">Единицы масштаба</div><div class="inp">километры (км)</div>
<div class="lbl">Масштаб при запуске</div><div class="inp">100 км</div>
<div class="btn">Сохранить настройки</div></div>
<div class="card"><h4>Сеть</h4><div class="stat">Домашний Wi-Fi: <i>подключён</i></div>
<div class="small">Аварийная точка RADAR: SSID RADAR. Точка работает 10 минут, если подключена домашняя сеть.</div></div>
</div></div><figcaption><b>Главная страница.</b> Радар и сеть. Схема по названиям полей прошивки, значения примерные.</figcaption></figure></div>
<h2>5. Радар: масштабы, самолёты, подписи, поиск</h2>
<h3>5.1. Масштабы</h3>
<p>Доступные масштабы: <b>6, 10, 20, 50, 100, 200, 400 и 926 км</b>. Короткое нажатие кнопки переключает их по кругу. Ручной выбор кнопкой сохраняется как масштаб по умолчанию и после выключения питания.</p>
<p>На странице <b>«Масштабы радара»</b> можно отметить, какие масштабы участвуют в переключении кнопкой, и задать время показа каждого при циклическом режиме.</p>

<h3>5.2. Как выглядит радар</h3>
<ul>
<li><b>Центр</b> — выбранный город или аэропорт.</li>
<li><b>Самолёты</b> — значки, повёрнутые по курсу. Вид значка выбирается на странице «Источники данных»: <b>жёлтый силуэт самолёта</b> или <b>красный треугольник</b>. У обоих есть фиолетовая линия направления движения. Размер значка — маленький, средний или крупный.</li>
<li><b>Выбранный самолёт</b> — обведён оранжевым пунктиром. Выделить его можно из списка «Самолёты поблизости».</li>
<li><b>Красные точки на краю</b> — самолёты дальше текущего масштаба. Нажмите кнопку или выберите масштаб побольше, чтобы их увидеть.</li>
<li><b>Следы</b> — линия, по которой самолёт летел. Включается на странице источников, длину истории можно задать.</li>
<li><b>Карта</b> — границы, реки и озёра под радаром. Включается отдельным переключателем.</li>
<li><b>Крупные аэропорты</b> — точка и трёхбуквенный код IATA каждого крупного аэропорта мира. Коды видны при масштабе 200 км и ближе. Включено по умолчанию; выключается переключателем на странице «Источники данных».</li>
</ul>

<div class="figs"><figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<defs><clipPath id="rc"><circle cx="120" cy="120" r="118"/></clipPath></defs>
<g clip-path="url(#rc)">
<rect width="240" height="240" fill="#07120f"/>
<path d="M4 150 Q60 118 92 168 T236 140" stroke="#3a86ff" stroke-width="2.5" fill="none"/>
<path d="M20 210 Q110 170 150 232" stroke="#3a86ff" stroke-width="2.5" fill="none"/>
<path d="M180 6 Q196 40 176 70 T206 120" stroke="#3a86ff" stroke-width="2" fill="none"/>
<g stroke="#1d4a3a" fill="none" stroke-width="1"><circle cx="120" cy="120" r="30"/><circle cx="120" cy="120" r="60"/><circle cx="120" cy="120" r="90"/></g>
<line x1="120" y1="0" x2="120" y2="240" stroke="#15362b"/><line x1="0" y1="120" x2="240" y2="120" stroke="#15362b"/>
<circle cx="120" cy="120" r="3" fill="#65ffb4"/>
<rect x="132" y="50" width="26" height="26" fill="none" stroke="#ff9b32" stroke-width="2" stroke-dasharray="4 3"/>
<g transform="translate(146,62) rotate(35) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><line x1="146" y1="62" x2="158" y2="48" stroke="#b07bff" stroke-width="1.5"/>
<text x="164" y="90" font-size="9" fill="#F8C024" font-family="DejaVu Sans, sans-serif">10600 м</text>
<text x="164" y="101" font-size="9" fill="#F8C024" font-family="DejaVu Sans, sans-serif">820 км/ч</text>
<g transform="translate(80,158) rotate(-60) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><g transform="translate(190,186) rotate(120) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><g transform="translate(96,88) rotate(-20) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><circle cx="26" cy="46" r="4" fill="#ff4d4d"/><circle cx="222" cy="104" r="4" fill="#ff4d4d"/>
<text x="120" y="20" text-anchor="middle" font-size="13" fill="#e5fff5" font-family="DejaVu Sans, sans-serif">МОСКВА</text>
<text x="120" y="226" text-anchor="middle" font-size="12" fill="#65ffb4" font-family="DejaVu Sans, sans-serif">SVO  TR: 4</text>
</g>
<circle cx="120" cy="120" r="118" fill="none" stroke="#2f7a5f" stroke-width="3"/>
</svg><figcaption><b>Радар.</b> Схема экрана: сверху название города, внизу трёхбуквенный код аэропорта и число самолётов. Самолёты — силуэты, синим показана карта. У выбранного самолёта оранжевый пунктир и подписи высоты и скорости. Красные точки — самолёты за пределами масштаба.</figcaption></figure></div>
<h3>5.3. Подписи самолётов</h3>
<p>На странице источников можно включить подписи: позывной, высота, скорость, курс, расстояние от центра, ICAO. Единицы подписей — метрические (км, км/ч) или авиационные (FL, kt, nm). Размер шрифта подписей выбирается в блоке «Подписи рядом с самолётом»: мелкий, средний или крупный.</p>

<h3>5.4. Автопоиск самолётов</h3>
<p>Если включён автопоиск и на экране нет ни одного самолёта в течение заданного времени, радар переходит к следующему масштабу и ищет дальше, вплоть до 400 км. Когда самолёт найден, радар остаётся на этом масштабе. Автопоиск не работает одновременно с циклическим показом масштабов.</p>

<h3>5.5. Поиск самолёта по ICAO</h3>
<p>Если функция включена, можно найти конкретный борт по его ICAO-коду (шестизначный код). Если борт попадает в зону радара, он будет выделен.</p>

<h3>5.6. Автомасштаб и случайный аэропорт</h3>
<p><b>Автомасштаб по числу самолётов.</b> Настраивается на странице «Масштабы». Если на экране самолётов больше, чем в поле «Максимум самолётов на экране» (по умолчанию 15), масштаб уменьшается на один шаг. Если самолётов нет минуту, масштаб увеличивается на шаг, но не больше 400 км. Между шагами проходит 15 секунд. Пока функция включена, она заменяет автопоиск из раздела 5.4. Галочкой её можно выключить: тогда снова работает автопоиск.</p>
<p><b>Случайный аэропорт.</b> Раз в заданное число минут (по умолчанию 10) центр радара и погода переходят на случайный аэропорт из списка, масштаб становится 50 км. Это временно: аэропорт, выбранный на главной странице, не меняется, и после перезагрузки снова включается он. Функцию можно выключить на той же странице. Если кнопкой листаются масштабы радара, после последнего масштаба появляется пункт аэропорта: на домашнем аэропорте — «Случайный аэропорт», на случайном — «Домашний аэропорт». Пункт подтверждается паузой, как «АВТО». «Домашний аэропорт» возвращает аэропорт с главной страницы с прежним масштабом и останавливает случайную смену, пока не выбран пункт «Случайный аэропорт» или не перезагружен прибор.</p>
<h3>5.7. Отслеживание выбранного самолёта</h3>
<p>Включается галкой на странице «Самолёты» (/aircraft) под выбором самолёта. Пока галка включена и самолёт выбран, на радаре нет других самолётов, их подписей и следов. Если выбранный самолёт уходит с экрана, масштаб увеличивается шагами, пока самолёт снова не появится. Когда он пропадает совсем на масштабе 926 км, отслеживание выключается само. Пока оно работает, автопоиск, автомасштаб по числу самолётов, листание по кругу и случайный аэропорт не меняют масштаб и аэропорт.</p>
<h2>6. Самолёты поблизости</h2>
<p>Страница «Самолёты поблизости» показывает список самолётов в текущем радиусе радара, отсортированный по расстоянию. Список обновляется примерно каждые 15 секунд. Для каждого самолёта видны позывной, ICAO, источник данных, расстояние, высота, скорость, курс и вертикальная скорость — если источник их передаёт.</p>
<p>Нажмите на самолёт, чтобы выделить его на радаре оранжевым пунктиром. Карта Stadia Maps и ключ для неё описаны в разделе 9.7. Выделение сохраняется, пока вы его не снимете или самолёт не пропадёт из зоны радара.</p>

<h2>7. Источники данных</h2>
<p>Страница «Источники данных» управляет тем, откуда берутся самолёты, и показывает их статус.</p>
<h3>7.1. Источники самолётов</h3>
<table>
<tr><th>Источник</th><th>Ключ</th><th>Интервал по умолчанию и ограничения</th></tr>
<tr><td>OpenSky Network</td><td>Нужны Client ID и Client Secret (раздел 9)</td><td>22 секунды; ручной ввод от 10 секунд. Для бесплатного доступа рекомендуется не чаще одного запроса в 23 секунды.</td></tr>
<tr><td>adsb.fi</td><td>Не нужен</td><td>Интервал по умолчанию, см. страницу источников.</td></tr>
<tr><td>airplanes.live</td><td>Не нужен</td><td>Интервал по умолчанию, см. страницу источников.</td></tr>
<tr><td>adsb.lol</td><td>Не нужен</td><td>Интервал по умолчанию, см. страницу источников.</td></tr>
<tr><td>adsb.one</td><td>Не нужен</td><td>Интервал по умолчанию, см. страницу источников.</td></tr>
<tr><td>FlyItalyADSB</td><td>Бесплатный ключ по e-mail</td><td>Опрос раз в 30 с, радиус до 500 км. По умолчанию выключен. См. раздел 9.2a.</td></tr>
<tr><td>Flightradar24</td><td>Нужен API-токен (платная подписка на API)</td><td>Минимальный интервал 30 секунд. Запросы расходуют API-кредиты.</td></tr>
</table>
<p>Каждый источник можно включить или выключить отдельно. Интервал задаётся в поле рядом, в допустимом интерфейсом диапазоне.</p>
<div class="warn">Интервалы и лимиты сервисов могут меняться. Если источник начал выдавать ошибки, проверьте его статус на странице источников и условия на официальном сайте сервиса.</div>

<h3>7.2. Статус источников</h3>
<p>Названия источников показаны разными цветами, статусы — белым текстом. Цвет лишь помогает различать сервисы и не означает состояние подключения.</p>

<h3>7.3. Подробная диагностика</h3>
<p>Блок «Подробная диагностика источников» обновляется каждые 15 секунд. Для каждого <b>включённого</b> источника показано: время последнего успешного ответа, время последней попытки, число принятых бортов, самый свежий возраст позиции (если источник его передаёт), последний HTTP-код и текст ошибки. Выключенные источники в диагностике не выводятся. Если ни один не включён, блок показывает пометку об этом. Время отсчитывается от включения прибора и сбрасывается при перезагрузке.</p>

<h3>7.4. Карта, следы, значок</h3>
<ul>
<li><b>Карта под радаром</b> — включается переключателем «Карта».</li>
<li><b>Крупные аэропорты</b> — включены по умолчанию. Выключаются переключателем «Показывать крупные аэропорты» на странице «Источники данных» (карточка «Карта под радаром»). Точка и код IATA; при масштабе 200 км и ближе выводятся коды. Аэропорт, выбранный для центра радара, выделен жёлтым.</li>
<li><b>Следы самолётов</b> — включаются переключателем «Следы»; по умолчанию длина истории 120 секунд.</li>
<li><b>Значок самолёта</b> — блок «Значок самолёта»: вид (силуэт или треугольник) и размер.</li>
</ul>

<h3>Примеры: «Источники данных»</h3><div class="figs"><figure><div class="mock"><div class="bar">Источники данных <span>RU | EN</span></div><div class="body">
<div class="stat"><i>OpenSky</i>: ОК, <i>adsb.fi</i>: ОК, <i>airplanes.live</i>: выкл., <i>adsb.lol</i>: ОК</div>
<div class="card"><h4>Источники самолётов</h4>
<div class="ck">☑ OpenSky Network · интервал 22,0 с</div>
<div class="ck">☑ adsb.fi</div>
<div class="ck">☐ airplanes.live</div>
<div class="ck">☑ adsb.lol</div>
<div class="ck">☐ Flightradar24 · токен не задан</div>
<div class="ck">☐ FlyItalyADSB · ключ не задан</div></div>
<div class="card"><h4>Значок самолёта</h4>
<div class="lbl">Вид значка</div><div class="inp">Жёлтый силуэт самолёта</div>
<div class="lbl">Размер значка</div><div class="inp">средний</div>
<div class="btn">Сохранить</div></div>
<div class="card"><h4>Подробная диагностика источников</h4>
<div class="small">Обновляется каждые 15 секунд. Выключенные источники не показываются.</div>
<div class="row"><span>adsb.fi · последний ответ</span><b>12 с назад</b></div>
<div class="row"><span>Принято бортов</span><b>84</b></div>
<div class="row"><span>HTTP-код</span><b>200</b></div>
<div class="row"><span>adsb.lol · последний ответ</span><b>7 с назад</b></div></div>
</div></div><figcaption><b>Источники данных.</b> Включение источников, значок самолёта и подробная диагностика.</figcaption></figure></div>
<h2>8. Погода</h2>
<p>Погода нужна для стилей часов с погодой (ветер, метео, метеостанция) и для строки погоды на экране. Настройка находится в разделе «Источники» → «Настройка источников погоды».</p>
<table>
<tr><th>Провайдер</th><th>Ключ</th><th>Что важно знать</th></tr>
<tr><td>Open-Meteo</td><td>Не нужен</td><td>Работает сразу. Температура, влажность, осадки, облачность, ветер, давление. Выбран по умолчанию.</td></tr>
<tr><td>OpenWeatherMap</td><td>Нужен</td><td>Обновление каждые 15 минут. Бесплатный тариф, см. раздел 9.</td></tr>
<tr><td>WeatherStack</td><td>Нужен</td><td>Бесплатно 100 запросов в месяц, поэтому обновление раз в 8 часов.</td></tr>
<tr><td>NOAA METAR</td><td>Не нужен</td><td>Погода выбранного аэропорта по данным METAR. Нужен аэропорт из списка на главной странице, а не произвольные координаты.</td></tr>
</table>
<p><b>Порядок настройки:</b></p>
<ol>
<li>Откройте «Источники» → «Настройка источников погоды».</li>
<li>В поле «Использовать для часов» выберите провайдера.</li>
<li>Если провайдер требует ключ, вставьте его в поле. Если ключ уже сохранён, поле пустое — оставьте его пустым, чтобы не менять.</li>
<li>Выберите единицы: температура °C или °F, давление гПа или мм рт. ст.</li>
<li>Нажмите «Сохранить». Новый провайдер запрашивается сразу.</li>
</ol>
<div class="box">Если погода не появляется, блок «Погода для часов» на странице источников покажет причину: нет Wi-Fi, нет ключа, ошибка провайдера или связи.</div>

<h2 class="pb">9. Регистрация и API-ключи</h2>
<p>Ниже — пошаговая регистрация для сервисов, которым нужны учётные данные. Адреса и названия разделов на сайтах со временем меняются, поэтому при расхождении ориентируйтесь на официальную справку сервиса. Не отправляйте ключи на сторонние сайты и не публикуйте их.</p>

<h3>9.1. OpenSky Network (бесплатно, OAuth2)</h3>
<ol>
<li>Откройте официальный сайт <b>opensky-network.org</b> и зарегистрируйтесь или войдите в аккаунт.</li>
<li>На странице аккаунта найдите раздел <b>API Clients</b> и создайте новый API-клиент.</li>
<li>Скачайте выданный файл <b>credentials.json</b>. Он содержит поля <code>clientId</code> и <code>clientSecret</code>.</li>
<li>На приборе откройте <b>«Источники данных» → OpenSky → «Загрузить credentials.json»</b>, выберите файл и подтвердите.</li>
<li>Если не хотите загружать файл, введите Client ID вручную, а Client Secret — в защищённое поле на странице источников.</li>
<li>Проверьте, что флажок <b>«Использовать OpenSky»</b> установлен, и нажмите «Сохранить».</li>
</ol>
<div class="box">OpenSky использует OAuth2 Client Credentials. Логин и пароль от сайта для прибора не подходят — нужны именно Client ID и Client Secret API-клиента. Официальная документация по авторизации: openskynetwork.github.io/opensky-api/rest.html</div>

<h3>9.2. Flightradar24 API (платный)</h3>
<div class="warn">Для этого источника нужна <b>отдельная подписка именно на API</b> с API-кредитами. Обычная подписка на сайт Flightradar24 доступа к API не даёт.</div>
<ol>
<li>Откройте портал Flightradar24 API (fr24api.flightradar24.com) и создайте аккаунт или войдите.</li>
<li>Перейдите в раздел <b>Subscription &amp; credits</b> и выберите и активируйте API-план.</li>
<li>Откройте <b>Key management</b> и нажмите <b>Create token</b>. Сохраните токен сразу в надёжном месте — значение может больше не показываться.</li>
<li>На приборе откройте «Источники данных» → Flightradar24, вставьте токен в поле <b>API token</b> и нажмите «Сохранить».</li>
</ol>
<p class="small">Документация: fr24api.flightradar24.com/docs/getting-started и fr24api.flightradar24.com/docs/authentication</p>

<h3>9.3. OpenWeatherMap (погода, бесплатный ключ)</h3>
<ol>
<li>Откройте сайт <b>openweathermap.org</b> и зарегистрируйтесь.</li>
<li>Подтвердите адрес электронной почты: письмо приходит на почту, которую вы указали.</li>
<li>В личном кабинете откройте раздел <b>API keys</b> и скопируйте ключ. Ключ может появиться не сразу, иногда через некоторое время после регистрации.</li>
<li>На приборе откройте «Источники» → «Настройка источников погоды», выберите OpenWeatherMap и вставьте ключ в поле. Нажмите «Сохранить».</li>
</ol>
<p>По описанию в этой инструкции бесплатный тариф не требует карты, но условия могут меняться — проверьте их на сайте перед регистрацией.</p>

<h3>9.4. WeatherStack (погода, бесплатный ключ)</h3>
<ol>
<li>Откройте сайт <b>weatherstack.com</b> и зарегистрируйтесь на бесплатный тариф.</li>
<li>Скопируйте <b>Access Key</b> из личного кабинета.</li>
<li>На приборе откройте «Настройка источников погоды», выберите WeatherStack и вставьте ключ. Нажмите «Сохранить».</li>
</ol>
<p>Бесплатный тариф ограничен количеством запросов в месяц, поэтому прибор обновляет погоду раз в 8 часов.</p>

<h3>9.5. Источники без ключей</h3>
<p>Для этих источников регистрация не нужна: <b>Open-Meteo</b>, <b>NOAA METAR</b> (aviationweather.gov), <b>adsb.fi</b>, <b>airplanes.live</b>, <b>adsb.lol</b>, <b>adsb.one</b>. Соблюдайте лимиты и условия использования каждого сервиса.</p>

<h3>9.6. Где хранятся ключи</h3>
<ul>
<li>Ключи и токены хранятся в памяти прибора.</li>
<li>В файл резервной копии настроек ключи <b>не попадают</b>. После восстановления из файла проверьте их на странице погоды и на странице источников.</li>
<li>Файл <b>credentials.json</b> от OpenSky — секретный. Не публикуйте его и не отправляйте посторонним.</li>
</ul>

<h3>9.7. Карта Stadia Maps (страница «Самолёты поблизости»)</h3>
<ul>
<li>Карта нужна только для страницы <b>/aircraft</b>. На радар на дисплее прибора она не влияет.</li>
<li>Зарегистрируйтесь на <a href="https://client.stadiamaps.com/"><b>client.stadiamaps.com</b></a> и создайте API-ключ. В <a href="https://client.stadiamaps.com/">личном кабинете</a> можно ограничить ключ по домену или IP.</li>
<li>Вставьте ключ в раздел «Карта (Stadia Maps)» на странице <b>/aircraft</b> и нажмите «Сохранить ключ». Ключ хранится в памяти прибора и не попадает в резервную копию.</li>
<li>Карту загружает браузер компьютера или телефона, на котором открыта страница. Поэтому на этом устройстве должен быть интернет.</li>
<li>Бесплатный тариф Stadia Maps только для разработки, оценки и некоммерческого использования. Для коммерческого проекта нужен платный план.</li>
<li>Значок самолёта на карте: «Самолёт» или «Треугольник». Выбор запоминается в этом браузере. Выбранный борт показан зелёным и крупнее остальных.</li>
<li>Клик по значку на карте выделяет борт на приборе и показывает его данные. Подписи на карте такие же, как на радаре: строки и единицы берутся из настроек подписей.</li>
</ul>
<h2 class="pb">10. Часы и приборы</h2>
<div class="figs"><figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<defs><clipPath id="ac"><circle cx="120" cy="120" r="118"/></clipPath></defs>
<g clip-path="url(#ac)">
<rect width="240" height="240" fill="#2a6fb0"/>
<rect y="120" width="240" height="120" fill="#8a5a2b"/>
<line x1="0" y1="120" x2="240" y2="120" stroke="#ffffff" stroke-width="2"/>
<g stroke="#ffffff" stroke-width="1.5"><line x1="100" y1="90" x2="140" y2="90"/><line x1="108" y1="75" x2="132" y2="75"/><line x1="100" y1="150" x2="140" y2="150"/><line x1="108" y1="165" x2="132" y2="165"/></g>
<path d="M50 60 A100 100 0 0 1 190 60" stroke="#ffffff" stroke-width="2" fill="none"/>
<polygon points="120,22 113,34 127,34" fill="#ff9b32"/>
<g transform="translate(120,120)"><rect x="-44" y="-3" width="30" height="6" fill="#F8C024"/><rect x="14" y="-3" width="30" height="6" fill="#F8C024"/><rect x="-6" y="-8" width="12" height="16" fill="#F8C024"/></g>
</g>
<circle cx="120" cy="120" r="118" fill="none" stroke="#2f7a5f" stroke-width="3"/>
</svg><figcaption><b>Авиагоризонт.</b> Небо и земля, шкала крена сверху, жёлтый силуэт самолёта по центру.</figcaption></figure><figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<circle cx="120" cy="120" r="118" fill="#05090a"/>
<circle cx="120" cy="120" r="108" fill="none" stroke="#2c4a40" stroke-width="2"/>
<g stroke="#9bd3b8" stroke-width="2"><line x1="120" y1="16" x2="120" y2="28"/><line x1="224" y1="120" x2="212" y2="120"/><line x1="120" y1="224" x2="120" y2="212"/><line x1="16" y1="120" x2="28" y2="120"/></g>
<line x1="120" y1="120" x2="120" y2="48" stroke="#e5fff5" stroke-width="5" stroke-linecap="round"/>
<line x1="120" y1="120" x2="172" y2="120" stroke="#e5fff5" stroke-width="3" stroke-linecap="round"/>
<line x1="120" y1="132" x2="110" y2="200" stroke="#ff9b32" stroke-width="2"/>
<circle cx="120" cy="120" r="5" fill="#ff9b32"/>
</svg><figcaption><b>Минимал.</b> Кольцо с отметками и стрелками времени.</figcaption></figure>
<figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<defs><clipPath id="mc"><circle cx="120" cy="120" r="118"/></clipPath></defs>
<g clip-path="url(#mc)">
<circle cx="120" cy="120" r="118" fill="#0b1f2c"/>
<circle cx="120" cy="120" r="108" fill="none" stroke="#2c5a70" stroke-width="2"/>
<g font-family="DejaVu Sans Mono, monospace" fill="#e5fff5">
<text x="120" y="70" text-anchor="middle" font-size="13" fill="#7fd3ff">UUEE 101030Z</text>
<text x="120" y="92" text-anchor="middle" font-size="13">27008KT 9999</text>
<text x="120" y="114" text-anchor="middle" font-size="13">SCT040 BKN080</text>
<text x="120" y="142" text-anchor="middle" font-size="26" font-weight="bold" fill="#ffd27a">12/03</text>
<text x="120" y="172" text-anchor="middle" font-size="14" fill="#7fd3ff">Q1013</text>
<text x="120" y="196" text-anchor="middle" font-size="11" fill="#9dbdaf">метео · QNH</text>
</g></g>
<circle cx="120" cy="120" r="118" fill="none" stroke="#2f7a5f" stroke-width="3"/>
</svg><figcaption><b>Погода: метео.</b> METAR-подобная строка, температура и давление QNH.</figcaption></figure></div>
<p>На странице «Часы» выбираются стили, которые можно переключать кнопкой, и длительность показа каждого. Отмеченный стиль без других не переключается.</p>
<h3>10.1. Приборы</h3>
<ul>
<li><b>Авиагоризонт</b> — небо и земля, шкала крена, метки тангажа. Плавное движение можно отключить.</li>
<li><b>Высотомер</b> — барабанные цифры высоты.</li>
<li><b>Гирокомпас</b> — картушка, делает один оборот за 60 секунд. Вращение можно отключить.</li>
<li><b>Хронограф</b> — бортовые часы с малыми циферблатами.</li>
<li><b>ILS / глиссада</b> — стрелки отклонения от курса и глиссады. Движение можно отключить.</li>
<li><b>Транспондер</b> — время в виде кода squawk.</li>
<li><b>TERRAIN</b> — профиль рельефа и предупреждение «земля близко». Движение можно отключить.</li>
</ul>
<h3>10.2. Погода и станция</h3>
<ul>
<li><b>Погода: ветер</b> — роза ветров и стрелка направления.</li>
<li><b>Погода: метео</b> — METAR-подобная строка, температура и давление QNH.</li>
<li><b>Метеостанция</b> — время, ветер, температура, влажность, осадки, облачность, давление.</li>
</ul>
<h3>10.3. Классические</h3>
<ul>
<li><b>Минимал</b> — кольцо с секундами.</li>
<li><b>Радар</b> — секундная стрелка.</li>
<li><b>Тёплый</b> — тёплая цветовая схема.</li>
<li><b>Ночной</b> — приглушённые цвета.</li>
</ul>
<div class="box">Стили погоды (ветер, метео, метеостанция) работают только при подключённом Wi-Fi и выбранном провайдере погоды.</div>
<h3>10.4. Автоматическое переключение и симуляция</h3>
<p>Можно задать автоматическое переключение стилей и время показа каждого. Отдельно включаются симуляция движения авиагоризонта и вращение шкалы гирокомпаса. Изменения нужно сохранить.</p>
<p>В настройках также выбирается режим после включения — радар или часы.</p>

<h3>Примеры: «Настройки часов»</h3><div class="figs"><figure><div class="mock"><div class="bar">Настройки часов <span>RU | EN</span></div><div class="body">
<div class="card"><h4>Стили часов</h4>
<div class="small">Отметьте стили, которые переключает кнопка, и время показа каждого.</div>
<div class="ck">☑ Авиагоризонт · 15 с</div>
<div class="ck">☑ Высотомер · 15 с</div>
<div class="ck">☑ Гирокомпас · 15 с</div>
<div class="ck">☑ Хронограф · 15 с</div>
<div class="ck">☑ ILS / глиссада · 15 с</div>
<div class="ck">☑ Транспондер · 15 с</div>
<div class="ck">☑ TERRAIN · 15 с</div>
<div class="ck">☐ Погода: ветер</div>
<div class="ck">☐ Погода: метео</div>
<div class="ck">☐ Метеостанция</div>
<div class="ck">☑ Минимал · 15 с</div>
<div class="ck">☑ Тёплый · 15 с</div>
<div class="ck">☑ Ночной · 15 с</div></div>
<div class="card"><h4>Симуляция приборов</h4>
<div class="ck">☑ Плавное движение авиагоризонта</div>
<div class="ck">☑ Вращение шкалы гирокомпаса</div>
<div class="lbl">Часовой пояс относительно UTC</div><div class="inp">+7</div>
<div class="btn">Включить часы</div></div>
</div></div><figcaption><b>Настройки часов.</b> Какие стили переключать кнопкой и время показа каждого.</figcaption></figure></div>
<h2>11. Время и синхронизация</h2>
<p>Часы берут время из интернета по протоколу NTP. На странице «Часы» доступны:</p>
<ul>
<li>кнопка <b>«Синхронизировать с браузером»</b> — передаёт прибору текущее время и часовой пояс устройства, с которого открыта страница. Работает и при прямом подключении к точке <b>RADAR</b>;</li>
<li>ручной часовой пояс относительно UTC;</li>
<li>адрес сервера NTP, по умолчанию <code>pool.ntp.org</code>; можно вернуть значение по умолчанию кнопкой сброса;</li>
<li>статус синхронизации.</li>
</ul>
<p>После включения часы сначала показывают резервное время <b>11:11, 1 января 2026 года</b> в выбранном поясе. Оно идёт как обычные часы, пока не придёт подтверждённое время из NTP или не будет выполнена синхронизация с браузером. После этого дата и время исправляются автоматически.</p>
<div class="warn">Если синхронизация не проходит, проверьте подключение к домашней сети и доступ к NTP-серверам. В режиме точки <b>RADAR</b> без интернета NTP может быть недоступен — тогда используйте кнопку «Синхронизировать с браузером».</div>

<h2>12. Сеть и IP-адрес</h2>
<p>Страница «Сеть и IP-адрес» находится в нижней части страницы «Конфигурация устройства».</p>
<table>
<tr><th>Режим</th><th>Когда использовать</th></tr>
<tr><td>DHCP</td><td>Обычный вариант: роутер сам выдаёт адрес.</td></tr>
<tr><td>Статический IP</td><td>Нужен, если адрес должен быть постоянным. Укажите IP устройства, шлюз роутера, маску подсети и DNS 1 и DNS 2.</td></tr>
</table>
<div class="warn">Перед сохранением статического адреса убедитесь, что он входит в подсеть роутера и не занят другим устройством. Если адрес выбран неверно, подключитесь к точке <b>RADAR</b>, откройте <code>http://192.168.4.1</code> и верните DHCP.</div>

<h2>13. Конфигурация: резервная копия, восстановление, сброс</h2>
<p>Страница «Конфигурация устройства» содержит:</p>
<ul>
<li><b>Сохранить конфигурацию</b> — скачивается JSON-файл с текущими настройками.</li>
<li><b>Загрузить конфигурацию</b> — выберите ранее сохранённый файл. Текущие настройки будут заменены.</li>
<li><b>Сброс настроек</b> — удаляет сохранённые настройки Wi-Fi, радара, часов и источников. Выполняется только после подтверждения.</li>
<li><b>Информация о приборе</b> — версия, память, состояние сети.</li>
</ul>
<div class="box">В файл резервной копии не входят пароль Wi-Fi, Client ID и Client Secret OpenSky, токены API и ключи погоды. После восстановления их нужно ввести заново или проверить. Файл с секретами OpenSky (credentials.json) храните отдельно.</div>

<h2>14. Безопасность</h2>
<ul>
<li>Пароль точки <b>RADAR</b> по умолчанию (<b>11223344</b>) общеизвестен. Точка доступна только до подключения домашней сети и 10 минут после запуска, если сеть уже подключена, поэтому не оставляйте прибор с открытой точкой там, где к ней могут подключиться посторонние.</li>
<li>Не публикуйте Client Secret, токены и ключи API в открытых репозиториях, скриншотах и сообщениях. Если секрет попал в открытый доступ, отзовите его на сайте сервиса и создайте новый.</li>
<li>Не открывайте адрес прибора из интернета: страницы настроек рассчитаны на домашнюю сеть.</li>
<li>Для безопасного переноса прибора сохраните конфигурацию, а ключи введите заново на новом месте.</li>
</ul>

<h2>15. Если что-то не работает</h2>
<table>
<tr><th>Симптом</th><th>Что проверить</th></tr>
<tr><td>Не открывается веб-интерфейс</td><td>Телефон и прибор в одной сети; адрес с <code>http://</code>, не <code>https://</code>; актуальный IP со стартового экрана; при отсутствии домашней сети — точка <b>RADAR</b>.</td></tr>
<tr><td>Прибор показывает «ПОДКЛЮЧИТЕСЬ К RADAR»</td><td>Проверьте имя и пароль сети, уровень сигнала и что сеть работает на 2,4 ГГц. После неудачи прибор возвращается к точке <b>RADAR</b>.</td></tr>
<tr><td>Нет самолётов</td><td>Статус и диагностика источников на странице «Источники данных»; включён ли хотя бы один источник; подключение к Wi-Fi.</td></tr>
<tr><td>Нет погоды</td><td>Блок «Погода для часов» покажет причину. Проверьте ключ и выбранного провайдера. Для NOAA нужен аэропорт из списка.</td></tr>
<tr><td>Неверное время</td><td>Проверьте NTP и часовой пояс; при отсутствии интернета нажмите «Синхронизировать с браузером».</td></tr>
<tr><td>Кнопка ведёт себя странно</td><td>Короткое и длинное нажатие различаются по времени. Для переключения радара и часов держите около 3 секунд.</td></tr>
<tr><td>Нужно начать заново</td><td>«Конфигурация» → «Сброс настроек» и подтверждение. Затем заново настройте Wi-Fi.</td></tr>
</table>
<p>Если проблема остаётся, сохраните конфигурацию и напишите в канал или в контакт, указанные ниже.</p>

<h2>16. Краткое руководство на английском</h2>
<ol>
<li>Power the device via USB. If home Wi-Fi is unavailable, connect to the <b>RADAR</b> network (default password 11223344) and open <code>http://192.168.4.1</code>.</li>
<li>Choose your home Wi-Fi network, enter its password, and save. The device restarts and connects.</li>
<li>Short press: next radar scale or next clock style. Hold about 3 seconds: switch radar/clock.</li>
<li>Data sources: enable the ones you want. OpenSky needs a Client ID and Secret from opensky-network.org (API Clients). Flightradar24 needs a paid API subscription and token.</li>
<li>Weather: choose a provider under Sources → Weather provider settings. Open-Meteo and NOAA METAR need no key. OpenWeatherMap and WeatherStack need a free key.</li>
<li>Backup: download the JSON configuration from the Device configuration page. Wi-Fi password and API keys are not included.</li>
</ol>

<hr>
<p class="small">Адреса сервисов и условия их использования могут меняться. Перед регистрацией проверяйте актуальные данные на официальных сайтах.<br>
Канал прибора: https://t.me/FLIGHT_RADAR_D_CLOCK<br>
Контакт по вопросам: https://t.me/dvynsk<br>
Сведения о программе и правах — на странице прибора: http://&lt;IP прибора&gt;/volpert</p>
<h2>17. Дополнение</h2>
<ul>
<li><b>Фильтр скорости.</b> В блоке «Фильтрация» на странице «Источники» задаётся скорость, км/ч: борта со скоростью не выше неё скрываются. По умолчанию 0 — скрываются только стоящие. Допустимо 0–300. Борта с неизвестной скоростью не скрываются.</li>
<li><b>Подписи с позывными.</b> В том же блоке задаётся их число, от 1 до 12; по умолчанию 5. Подписываются ближайшие видимые борта, скрытые фильтрами подписей не занимают.</li>
<li><b>Свежесть позиции.</b> Борт показывается, пока его позиция не старше 180 секунд. Старые позиции не рисуются.</li>
<li><b>Автомасштаб.</b> Учитывает только видимые борта. Если их нет больше минуты, масштаб увеличивается на один шаг, но не дальше 400 км.</li>
<li><b>Интервал опроса FR24 Standard API.</b> Не чаще одного запроса в 5 секунд; меньшее значение в форме не принимается.</li>
<li><b>Сохранение настроек фильтров.</b> Галка и поля фильтров сохраняются вместе с остальными настройками источников.</li>
</ul>

<h2 class="pb">Приложение А. Подключение платы и дисплея</h2>
<p>Понадобятся плата ESP32-C3 Super Mini, круглый дисплей GC9A01 240×240 с интерфейсом SPI и провода. USB-кабель должен передавать данные, а не только питание.</p>
<table><tr><th>Дисплей</th><th>Плата ESP32-C3</th><th>Назначение</th></tr>
<tr><td>VCC</td><td>3V3</td><td>питание дисплея</td></tr>
<tr><td>GND</td><td>GND</td><td>общий провод</td></tr>
<tr><td>SCL (SCLK)</td><td>GPIO4</td><td>тактовый сигнал SPI</td></tr>
<tr><td>SDA (MOSI)</td><td>GPIO3</td><td>данные на дисплей</td></tr>
<tr><td>DC</td><td>GPIO10</td><td>выбор данные/команда</td></tr>
<tr><td>CS</td><td>GPIO1</td><td>выбор дисплея на шине</td></tr>
<tr><td>RST</td><td>GPIO0</td><td>сброс дисплея</td></tr>
<tr><td>BL</td><td>3V3</td><td>подсветка</td></tr></table>
<ul>
<li>Сигнальные линии (SCL, SDA, DC, CS, RST) работают на 3,3 В. Выходы ESP32-C3 тоже 3,3 В, поэтому 5 В на них подавать нельзя.</li>
<li>Если на модуле дисплея есть надпись 5V или регулятор на входе питания, сверьте подключение с документацией модуля. Сигналы всё равно остаются на 3,3 В.</li>
<li>Кнопка управления — кнопка BOOT на самой плате (GPIO9). Отдельного подключения не нужно.</li>
<li>MISO не используется, его к дисплею подключать не нужно.</li>
</ul>
)HTML";

// Инструкция на английском (выбирается, если в интерфейсе выбран английский).
static const char INSTRUCTION_EN[] = R"HTML(
<div class="cover">
<h1>Flight Radar-D &amp; Clock</h1>
<p class="sub">Detailed manual: device, web interface and API key registration</p>
<p>A device based on ESP32-C3 with a round 240×240 screen. It shows nearby aircraft on a radar and works as a set of aviation-style clocks with weather. Everything is configured through a browser on a phone or computer.</p>
<div class="box"><b>Contents:</b> Wi-Fi connection, radar, clocks and instruments, data sources, weather, API key registration, backups, troubleshooting. The firmware itself is not described in this manual.</div>
</div>

<h2>Contents</h2>
<ol class="toc">
<li>What you need</li>
<li>Power on and Wi-Fi connection</li>
<li>Device button</li>
<li>Main settings page</li>
<li>Radar: scales, aircraft, labels, search</li>
<li>Nearby aircraft</li>
<li>Data sources</li>
<li>Weather</li>
<li>Registration and API keys</li>
<li>Clocks and instruments</li>
<li>Time and synchronization</li>
<li>Network and IP address</li>
<li>Configuration: backup, restore, reset</li>
<li>Security</li>
<li>If something does not work</li>
<li>Quick start (English)</li>
<li>Addendum</li>
</ol>

<h2>1. What you need</h2>
<ul>
<li>The device with a USB power cable.</li>
<li>A home Wi-Fi network on <b>2.4 GHz</b>. The device cannot see 5 GHz networks.</li>
<li>A phone or computer with a browser for setup.</li>
<li>For some data sources: accounts and keys (see section 9). Without them the radar and clocks still work, but some data may be unavailable.</li>
</ul>

<h2>2. Power on and Wi-Fi connection</h2>
<h3>2.1. First power-on without a home network</h3>
<ol>
<li>Plug the device into a USB power source.</li>
<li>If the home Wi-Fi is not set up or does not connect, the device creates its own access point <b>RADAR</b>.</li>
<li>On your phone or computer, open the Wi-Fi list and connect to <b>RADAR</b>. The access point password is shown on the main settings page; by default it is <b>11223344</b>.</li>
<li>Open <b>http://192.168.4.1</b> in a browser.</li>
<li>Choose your home network from the list ("Scan networks") or type its name, enter the password and press "Save".</li>
<li>The device restarts and connects to your home network.</li>
</ol>
<div class="warn">If your system says the <b>RADAR</b> network has no internet access, choose to stay connected. The device does not need internet access to serve its settings pages on the local address.</div>

<h3>2.2. Startup screen</h3>
<table>
<tr><th>Situation</th><th>What the device shows</th></tr>
<tr><td>Home Wi-Fi is connected</td><td>The text "YOUR NETWORK", the network name (SSID), the IP address and the web-interface address such as <code>http://192.168.x.x</code>. The screen stays for 10 seconds, then the radar or clock opens, depending on settings.</td></tr>
<tr><td>Home Wi-Fi is not connected</td><td>The texts "HOME WI-FI NOT CONNECTED" / "CONNECT TO RADAR", the <b>RADAR</b> network name and the address <code>HTTP://192.168.4.1</code>. The screen stays for up to 5 minutes or until you press the button, then the device switches to the clock. The <b>RADAR</b> access point and the web server keep working.</td></tr>
</table>
<p>The address on the home network can change after a router restart. The current address is always shown on the startup screen and at the top of the main page.</p>

<h3>2.3. Emergency RADAR access point</h3>
<p>If the home network is connected, the <b>RADAR</b> access point works for 10 minutes after startup and then turns off. This way it does not stay open to others. If there is no home network, the access point stays on until you connect to it or set up Wi-Fi.</p>

<h2>3. Device button</h2>
<table>
<tr><th>Action</th><th>Result</th></tr>
<tr><td>Short press</td><td>On the radar: next scale. In the clocks: next style. In automatic cycling mode the scales change by themselves.</td></tr>
<tr><td>Hold for about 3 seconds</td><td>Switches between the radar and the clock.</td></tr>
</table>
<p>A long press is recognised by how long the button is held when released, so it works even while the device is busy with a data request.</p>

<h2>4. Main settings page</h2>
<p>Open the device address in a browser. The top of the page shows the network mode and the IP address; there is a RU / EN language switch.</p>
<table>
<tr><th>Block</th><th>What you set</th></tr>
<tr><td>Emergency RADAR access point</td><td>Access point name, password, address and working time (10 minutes when the home network is connected).</td></tr>
<tr><td>Wi-Fi</td><td>Home network name and password. If you leave the password field empty when saving, the current password is kept.</td></tr>
<tr><td>Radar: capital and airport</td><td>A list of 189 airports (see below). Choosing one fills in the city, coordinates and airport code.</td></tr>
<tr><td>City name on screen</td><td>Up to 24 characters, shown on the radar and in the clocks.</td></tr>
<tr><td>Center coordinates</td><td>Latitude and longitude. You can type them manually if your point is not in the list.</td></tr>
<tr><td>Scale units</td><td>Kilometres or miles.</td></tr>
<tr><td>Custom scale</td><td>Any value from 0.1 to 926 km (500 NM). Empty — choose a scale from the list.</td></tr>
<tr><td>Startup scale</td><td>Which scale is shown after power-on.</td></tr>
</table>
<h3>Airport list</h3>
<p>The list contains 189 airports. First come 125 Russian airports sorted alphabetically by city name (numbers 1–125), then 64 foreign airports — 4 Kyrgyz airports and 60 world hubs — also sorted alphabetically (numbers 126–189). The numbers are shown in the list. The full list with IATA and ICAO codes and coordinates is in the <b>AIRPORTS_LIST</b> file supplied with the firmware.</p>
<div class="box">The selected airport sets the radar centre and the NOAA METAR weather station. NOAA weather needs an airport from the list, not arbitrary coordinates.</div>

<div class="figs">
<figure><div class="mock"><div class="bar">Flight Radar-D &amp; Clock <span>RU | EN</span></div><div class="body">
<div class="small">Режим сети: DHCP · IP 192.168.1.50</div>
<div class="card"><h4>Радар</h4>
<div class="lbl">Столица и аэропорт</div><div class="inp">Москва — Шереметьево (SVO)</div>
<div class="lbl">Название города на экране</div><div class="inp">Москва</div>
<div class="lbl">Широта центра</div><div class="inp">55.972600</div>
<div class="lbl">Долгота центра</div><div class="inp">37.414600</div>
<div class="lbl">Единицы масштаба</div><div class="inp">километры (км)</div>
<div class="lbl">Масштаб при запуске</div><div class="inp">100 км</div>
<div class="btn">Сохранить настройки</div></div>
<div class="card"><h4>Сеть</h4><div class="stat">Домашний Wi-Fi: <i>подключён</i></div>
<div class="small">Аварийная точка RADAR: SSID RADAR. Точка работает 10 минут, если подключена домашняя сеть.</div></div>
</div></div><figcaption><b>Main page.</b> Radar and network. Layout follows the firmware field names; values are examples.</figcaption></figure>
</div>

<h2>5. Radar: scales, aircraft, labels, search</h2>
<h3>5.1. Scales</h3>
<p>Available scales: <b>6, 10, 20, 50, 100, 200, 400 and 926 km</b>. A short press of the button cycles through them. A scale you select with the button is saved as the default and restored after power-off.</p>
<p>On the <b>Radar scales</b> page you can mark which scales take part in button switching and set the display time for each scale in cycling mode.</p>

<h3>5.2. How the radar looks</h3>
<ul>
<li><b>Centre</b> — the chosen city or airport.</li>
<li><b>Aircraft</b> — icons rotated to the heading. The icon type is chosen on the Data sources page: <b>yellow aircraft silhouette</b> or <b>red triangle</b>. Both have a purple heading line. Size: small, medium or large.</li>
<li><b>Selected aircraft</b> — outlined with an orange dashed square. You can select it from the "Nearby aircraft" list.</li>
<li><b>Red dots at the edge</b> — aircraft beyond the current scale. Press the button or choose a larger scale to see them.</li>
<li><b>Trails</b> — the line the aircraft has flown. Enabled on the sources page; you can set the history length.</li>
<li><b>Map</b> — borders, rivers and lakes under the radar. Enabled with its own switch.</li>
<li><b>Large airports</b> — a dot and the three-letter IATA code of every large airport in the world. Codes are shown at 200 km scale and closer. On by default; it can be turned off on the "Data sources" page, in the "Radar map" card.</li>
</ul>
<div class="figs">
<figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<defs><clipPath id="rc"><circle cx="120" cy="120" r="118"/></clipPath></defs>
<g clip-path="url(#rc)">
<rect width="240" height="240" fill="#07120f"/>
<path d="M4 150 Q60 118 92 168 T236 140" stroke="#3a86ff" stroke-width="2.5" fill="none"/>
<path d="M20 210 Q110 170 150 232" stroke="#3a86ff" stroke-width="2.5" fill="none"/>
<path d="M180 6 Q196 40 176 70 T206 120" stroke="#3a86ff" stroke-width="2" fill="none"/>
<g stroke="#1d4a3a" fill="none" stroke-width="1"><circle cx="120" cy="120" r="30"/><circle cx="120" cy="120" r="60"/><circle cx="120" cy="120" r="90"/></g>
<line x1="120" y1="0" x2="120" y2="240" stroke="#15362b"/><line x1="0" y1="120" x2="240" y2="120" stroke="#15362b"/>
<circle cx="120" cy="120" r="3" fill="#65ffb4"/>
<rect x="132" y="50" width="26" height="26" fill="none" stroke="#ff9b32" stroke-width="2" stroke-dasharray="4 3"/>
<g transform="translate(146,62) rotate(35) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><line x1="146" y1="62" x2="158" y2="48" stroke="#b07bff" stroke-width="1.5"/>
<text x="164" y="90" font-size="9" fill="#F8C024" font-family="DejaVu Sans, sans-serif">10600 м</text>
<text x="164" y="101" font-size="9" fill="#F8C024" font-family="DejaVu Sans, sans-serif">820 км/ч</text>
<g transform="translate(80,158) rotate(-60) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><g transform="translate(190,186) rotate(120) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><g transform="translate(96,88) rotate(-20) scale(1.00)"><polygon points="0,-10 1.6,-6 1.6,-2 8,4 8,2 1.6,-2 1.6,7 3.5,9.5 3.5,10.5 0,9.5 -3.5,10.5 -3.5,9.5 -1.6,7 -1.6,-2 -8,2 -8,4 -1.6,-2 -1.6,-6" fill="#F8C024"/></g><circle cx="26" cy="46" r="4" fill="#ff4d4d"/><circle cx="222" cy="104" r="4" fill="#ff4d4d"/>
<text x="120" y="20" text-anchor="middle" font-size="13" fill="#e5fff5" font-family="DejaVu Sans, sans-serif">МОСКВА</text>
<text x="120" y="226" text-anchor="middle" font-size="12" fill="#65ffb4" font-family="DejaVu Sans, sans-serif">SVO  TR: 4</text>
</g>
<circle cx="120" cy="120" r="118" fill="none" stroke="#2f7a5f" stroke-width="3"/>
</svg><figcaption><b>Radar.</b> Schematic: city name at the top, three-letter airport code and aircraft count at the bottom. Aircraft are silhouettes, the map is blue. The selected aircraft has an orange dashed outline and altitude and speed labels. Red dots mark aircraft beyond the scale.</figcaption></figure>
</div>

<h3>5.3. Aircraft labels</h3>
<p>On the sources page you can enable labels: callsign, altitude, speed, heading, distance from the centre and ICAO. Units are metric (km, km/h) or aviation (FL, kt, nm). The label font size is set in the "Labels next to aircraft" block: small, medium or large.</p>

<h3>5.4. Automatic aircraft search</h3>
<p>If automatic search is enabled and no aircraft is visible for the set time, the radar moves to the next scale and keeps searching up to 400 km. When an aircraft is found, the radar stays on that scale. Automatic search does not work together with cycling through scales.</p>

<h3>5.5. Search by ICAO</h3>
<p>If enabled, you can find a specific aircraft by its six-character ICAO code. If the aircraft enters the radar area, it is highlighted.</p>

<h3>5.6. Auto-scale and random airport</h3>
<p><b>Auto-scale by aircraft count.</b> Set on the "Scales" page. If more aircraft are on screen than the "Maximum aircraft on screen" field allows (default 15), the scale decreases by one step. If there are no aircraft for one minute, the scale increases by one step, up to 400 km. There are 15 seconds between steps. While this is on, it replaces the auto-search from section 5.4. Untick it to turn it off: the auto-search then works again.</p>
<p><b>Random airport.</b> Every set number of minutes (default 10), the radar centre and weather switch to a random airport from the list, and the scale becomes 50 km. This is temporary: the airport chosen on the main page does not change, and it is used again after a restart. The feature can be turned off on the same page. When the button pages through the radar scales, after the last scale an airport item appears: on the home airport it is "Random airport", on a random airport it is "Home airport". It is confirmed with a pause, like "AUTO". "Home airport" returns to the airport from the main page with the previous scale and stops random switching until the "Random airport" item is chosen or the device is restarted.</p>
<h3>5.7. Tracking the selected aircraft</h3>
<p>It is turned on by the checkbox on the Aircraft page (/aircraft) under the aircraft selection. While it is on and an aircraft is selected, the radar shows no other aircraft, labels or trails. If the selected aircraft leaves the screen, the scale increases in steps until it appears again. When it is gone completely at the 926 km scale, tracking switches itself off. While tracking works, auto-search, auto-scale by aircraft count, the scale loop and the random airport do not change the scale or airport.</p>
<h2>6. Nearby aircraft</h2>
<p>The "Nearby aircraft" page lists aircraft within the current radar range, sorted by distance. The list refreshes about every 15 seconds. For each aircraft you see the callsign, ICAO, data source, distance, altitude, speed, heading and vertical speed when the source provides them.</p>
<p>Press an aircraft to highlight it on the radar with an orange dashed outline. The highlight stays until you clear it or the aircraft leaves the radar area.</p>

<h2>7. Data sources</h2>
<p>The "Data sources" page controls where the aircraft data comes from and shows their status.</p>
<h3>7.1. Aircraft sources</h3>
<table>
<tr><th>Source</th><th>Key</th><th>Default interval and limits</th></tr>
<tr><td>OpenSky Network</td><td>Client ID and Client Secret needed (section 9)</td><td>22 seconds; manual entry from 10 seconds. For free access, no more than one request every 23 seconds is recommended.</td></tr>
<tr><td>adsb.fi</td><td>Not needed</td><td>Default interval, see the sources page.</td></tr>
<tr><td>airplanes.live</td><td>Not needed</td><td>Default interval, see the sources page.</td></tr>
<tr><td>adsb.lol</td><td>Not needed</td><td>Default interval, see the sources page.</td></tr>
<tr><td>adsb.one</td><td>Not needed</td><td>Default interval, see the sources page.</td></tr>
<tr><td>FlyItalyADSB</td><td>Free key by e-mail</td><td>Polling every 30 s, radius up to 500 km. Off by default. See section 9.2a.</td></tr>
<tr><td>Flightradar24</td><td>API token needed (paid API subscription)</td><td>Minimum interval 30 seconds. Requests use API credits.</td></tr>
</table>
<p>Each source can be enabled or disabled separately. The interval is set in the field next to it, within the range allowed by the interface.</p>
<div class="warn">Service intervals and limits may change. If a source starts returning errors, check its status on the sources page and the terms on the service's official website.</div>

<h3>7.2. Source status</h3>
<p>Source names are shown in different colours and status text is white. The colour only helps tell the services apart and does not mean the connection state.</p>

<h3>7.3. Detailed diagnostics</h3>
<p>The "Detailed source diagnostics" block refreshes every 15 seconds. For each <b>enabled</b> source it shows: time of the last successful response, time of the last attempt, number of aircraft received, freshest position age (if the source provides it), last HTTP code and error text. Disabled sources are not shown. If none is enabled, the block says so. Times count from power-on and reset on restart.</p>

<div class="figs">
<figure><div class="mock"><div class="bar">Источники данных <span>RU | EN</span></div><div class="body">
<div class="stat"><i>OpenSky</i>: ОК, <i>adsb.fi</i>: ОК, <i>airplanes.live</i>: выкл., <i>adsb.lol</i>: ОК</div>
<div class="card"><h4>Источники самолётов</h4>
<div class="ck">☑ OpenSky Network · интервал 22,0 с</div>
<div class="ck">☑ adsb.fi</div>
<div class="ck">☐ airplanes.live</div>
<div class="ck">☑ adsb.lol</div>
<div class="ck">☐ Flightradar24 · токен не задан</div>
<div class="ck">☐ FlyItalyADSB · ключ не задан</div></div>
<div class="card"><h4>Значок самолёта</h4>
<div class="lbl">Вид значка</div><div class="inp">Жёлтый силуэт самолёта</div>
<div class="lbl">Размер значка</div><div class="inp">средний</div>
<div class="btn">Сохранить</div></div>
<div class="card"><h4>Подробная диагностика источников</h4>
<div class="small">Обновляется каждые 15 секунд. Выключенные источники не показываются.</div>
<div class="row"><span>adsb.fi · последний ответ</span><b>12 с назад</b></div>
<div class="row"><span>Принято бортов</span><b>84</b></div>
<div class="row"><span>HTTP-код</span><b>200</b></div>
<div class="row"><span>adsb.lol · последний ответ</span><b>7 с назад</b></div></div>
</div></div><figcaption><b>Data sources.</b> Enabling sources, the aircraft icon and detailed diagnostics. Layout and values are examples.</figcaption></figure>
</div>

<h3>7.4. Map, trails, icon</h3>
<ul>
<li><b>Map under the radar</b> — enabled with the "Map" switch.</li>
<li><b>Large airports</b> — on by default. Turn it off with the "Show large airports" switch on the "Data sources" page, in the "Radar map" card. A dot and the IATA code; codes are shown at 200 km scale and closer. The airport selected as the radar centre is highlighted in yellow.</li>
<li><b>Aircraft trails</b> — enabled with the "Trails" switch; the default history is 120 seconds.</li>
<li><b>Aircraft icon</b> — the "Aircraft marker" block: type (silhouette or triangle) and size.</li>
</ul>

<h2>8. Weather</h2>
<p>Weather is used by the clock styles with weather (wind, METAR, weather station) and by the weather line on the screen. The settings are on the "Sources" page → "Weather provider settings".</p>
<table>
<tr><th>Provider</th><th>Key</th><th>What to know</th></tr>
<tr><td>Open-Meteo</td><td>Not needed</td><td>Works immediately. Temperature, humidity, precipitation, cloud cover, wind, pressure. Default choice.</td></tr>
<tr><td>OpenWeatherMap</td><td>Needed</td><td>Updates every 15 minutes. Free plan, see section 9.</td></tr>
<tr><td>WeatherStack</td><td>Needed</td><td>100 free requests per month, so updates happen every 8 hours.</td></tr>
<tr><td>NOAA METAR</td><td>Not needed</td><td>Weather of the selected airport from METAR data. An airport from the list on the main page is needed, not arbitrary coordinates.</td></tr>
</table>
<p><b>Setup:</b></p>
<ol>
<li>Open "Sources" → "Weather provider settings".</li>
<li>In the "Use for clocks" field choose the provider.</li>
<li>If the provider needs a key, paste it into the field. If a key is already saved, the field is empty — leave it empty to keep it.</li>
<li>Choose units: temperature °C or °F, pressure hPa or mmHg.</li>
<li>Press "Save". The new provider is requested at once.</li>
</ol>
<div class="box">If no weather appears, the "Weather for clocks" block on the sources page shows the reason: no Wi-Fi, no key, a provider error or a connection error.</div>

<h2 class="pb">9. Registration and API keys</h2>
<p>Below are step-by-step instructions for services that need credentials. Site addresses and section names change over time, so if something differs, follow the service's official help. Do not send keys to third-party sites and do not publish them.</p>

<h3>9.1. OpenSky Network (free, OAuth2)</h3>
<ol>
<li>Open the official site <b>opensky-network.org</b> and sign up or log in.</li>
<li>On your account page find the <b>API Clients</b> section and create a new API client.</li>
<li>Download the issued file <b>credentials.json</b>. It contains the fields <code>clientId</code> and <code>clientSecret</code>.</li>
<li>On the device open <b>Data sources → OpenSky → "Upload credentials.json"</b>, choose the file and confirm.</li>
<li>If you do not want to upload the file, type the Client ID manually and enter the Client Secret in the protected field on the sources page.</li>
<li>Make sure the <b>"Use OpenSky"</b> checkbox is ticked and press "Save".</li>
</ol>
<div class="box">OpenSky uses OAuth2 Client Credentials. Your website login and password do not work for the device — you need the Client ID and Client Secret of the API client. Official authentication documentation: openskynetwork.github.io/opensky-api/rest.html</div>

<h3>9.2. Flightradar24 API (paid)</h3>
<div class="warn">This source needs a <b>separate API subscription</b> with API credits. A regular Flightradar24 website subscription does not give API access.</div>
<ol>
<li>Open the Flightradar24 API portal (fr24api.flightradar24.com), sign up or log in.</li>
<li>Go to <b>Subscription &amp; credits</b> and choose and activate an API plan.</li>
<li>Open <b>Key management</b> and press <b>Create token</b>. Save the token somewhere safe immediately — the value may not be shown again.</li>
<li>On the device open Data sources → Flightradar24, paste the token into the <b>API token</b> field and press "Save".</li>
</ol>
<p class="small">Documentation: fr24api.flightradar24.com/docs/getting-started and fr24api.flightradar24.com/docs/authentication</p>

<h3>9.3. OpenWeatherMap (weather, free key)</h3>
<ol>
<li>Open <b>openweathermap.org</b> and sign up.</li>
<li>Confirm your email address: the message is sent to the address you entered.</li>
<li>In your account open the <b>API keys</b> section and copy the key. The key may appear with a delay after registration.</li>
<li>On the device open "Sources" → "Weather provider settings", choose OpenWeatherMap and paste the key. Press "Save".</li>
</ol>
<p>As described in this manual, the free plan does not require a card, but terms can change — check them on the site before signing up.</p>

<h3>9.4. WeatherStack (weather, free key)</h3>
<ol>
<li>Open <b>weatherstack.com</b> and sign up for the free plan.</li>
<li>Copy the <b>Access Key</b> from your account dashboard.</li>
<li>On the device open "Weather provider settings", choose WeatherStack and paste the key. Press "Save".</li>
</ol>
<p>The free plan is limited in requests per month, so the device updates the weather every 8 hours.</p>

<h3>9.5. Sources without keys</h3>
<p>No registration is needed for: <b>Open-Meteo</b>, <b>NOAA METAR</b> (aviationweather.gov), <b>adsb.fi</b>, <b>airplanes.live</b>, <b>adsb.lol</b>, <b>adsb.one</b>. Follow the limits and terms of each service.</p>

<h3>9.6. Where keys are stored</h3>
<ul>
<li>Keys and tokens are stored in the device memory.</li>
<li>Keys are <b>not</b> included in the settings backup file. After restoring from a file, check them on the weather page and the sources page.</li>
<li>The OpenSky <b>credentials.json</b> file is secret. Do not publish it or send it to anyone.</li>
</ul>

<h3>9.7. Stadia Maps map (nearby aircraft page)</h3>
<ul>
<li>The map is used only on the <b>/aircraft</b> page. It does not affect the radar on the device display.</li>
<li>Register at <a href="https://client.stadiamaps.com/"><b>client.stadiamaps.com</b></a> and create an API key. In the <a href="https://client.stadiamaps.com/">dashboard</a> you can restrict the key by domain or IP.</li>
<li>Paste the key into the "Map (Stadia Maps)" section of the <b>/aircraft</b> page and click "Save key". The key is kept in the device memory and is not included in the backup.</li>
<li>The map is loaded by the browser of the computer or phone where the page is open, so that device needs internet access.</li>
<li>The free Stadia Maps plan is for development, evaluation and non-commercial use only. A commercial project needs a paid plan.</li>
<li>Aircraft icon on the map: "Plane" or "Triangle". The choice is remembered in this browser. The selected aircraft is shown in green and larger.</li>
<li>Clicking an aircraft icon on the map highlights it on the device and shows its details. Map labels use the same lines and units as the radar label settings.</li>
</ul>
<h2 class="pb">10. Clocks and instruments</h2>
<p>The "Clock settings" page selects the styles you can switch with the button and how long each one is shown. A single ticked style does not switch to another.</p>
<h3>10.1. Instruments</h3>
<ul>
<li><b>Attitude indicator</b> — sky and ground, bank scale, pitch marks. Smooth motion can be turned off.</li>
<li><b>Altimeter</b> — drum-style altitude digits.</li>
<li><b>Gyrocompass</b> — a compass card making one turn every 60 seconds. Rotation can be turned off.</li>
<li><b>Chronograph</b> — cockpit clock with small dials.</li>
<li><b>ILS / glideslope</b> — deviation needles for course and glide path. Motion can be turned off.</li>
<li><b>Transponder</b> — time shown as a squawk code.</li>
<li><b>TERRAIN</b> — terrain profile and the "terrain close" warning. Motion can be turned off.</li>
</ul>
<h3>10.2. Weather and station</h3>
<ul>
<li><b>Weather: wind</b> — wind rose and direction arrow.</li>
<li><b>Weather: METAR</b> — METAR-style string, temperature and QNH pressure.</li>
<li><b>Weather station</b> — time, wind, temperature, humidity, precipitation, cloud cover, pressure.</li>
</ul>
<h3>10.3. Classic</h3>
<ul>
<li><b>Minimal</b> — ring with seconds.</li>
<li><b>Radar</b> — second hand.</li>
<li><b>Warm</b> — warm colour scheme.</li>
<li><b>Night</b> — dimmed colours.</li>
</ul>
<div class="box">Weather styles (wind, METAR, weather station) work only with Wi-Fi connected and a weather provider selected.</div>
<h3>10.4. Automatic switching and simulation</h3>
<p>You can set automatic style switching and the display time for each style. Smooth attitude motion and gyrocompass rotation can be enabled separately. Save the changes.</p>
<p>The settings also choose the mode after power-on: radar or clock.</p>

<div class="figs">
<figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<defs><clipPath id="ac"><circle cx="120" cy="120" r="118"/></clipPath></defs>
<g clip-path="url(#ac)">
<rect width="240" height="240" fill="#2a6fb0"/>
<rect y="120" width="240" height="120" fill="#8a5a2b"/>
<line x1="0" y1="120" x2="240" y2="120" stroke="#ffffff" stroke-width="2"/>
<g stroke="#ffffff" stroke-width="1.5"><line x1="100" y1="90" x2="140" y2="90"/><line x1="108" y1="75" x2="132" y2="75"/><line x1="100" y1="150" x2="140" y2="150"/><line x1="108" y1="165" x2="132" y2="165"/></g>
<path d="M50 60 A100 100 0 0 1 190 60" stroke="#ffffff" stroke-width="2" fill="none"/>
<polygon points="120,22 113,34 127,34" fill="#ff9b32"/>
<g transform="translate(120,120)"><rect x="-44" y="-3" width="30" height="6" fill="#F8C024"/><rect x="14" y="-3" width="30" height="6" fill="#F8C024"/><rect x="-6" y="-8" width="12" height="16" fill="#F8C024"/></g>
</g>
<circle cx="120" cy="120" r="118" fill="none" stroke="#2f7a5f" stroke-width="3"/>
</svg><figcaption><b>Attitude indicator.</b> Sky and ground, bank scale at the top, yellow aircraft silhouette in the centre.</figcaption></figure>
<figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<circle cx="120" cy="120" r="118" fill="#05090a"/>
<circle cx="120" cy="120" r="108" fill="none" stroke="#2c4a40" stroke-width="2"/>
<g stroke="#9bd3b8" stroke-width="2"><line x1="120" y1="16" x2="120" y2="28"/><line x1="224" y1="120" x2="212" y2="120"/><line x1="120" y1="224" x2="120" y2="212"/><line x1="16" y1="120" x2="28" y2="120"/></g>
<line x1="120" y1="120" x2="120" y2="48" stroke="#e5fff5" stroke-width="5" stroke-linecap="round"/>
<line x1="120" y1="120" x2="172" y2="120" stroke="#e5fff5" stroke-width="3" stroke-linecap="round"/>
<line x1="120" y1="132" x2="110" y2="200" stroke="#ff9b32" stroke-width="2"/>
<circle cx="120" cy="120" r="5" fill="#ff9b32"/>
</svg><figcaption><b>Minimal.</b> Ring with marks and time hands.</figcaption></figure>
<figure><svg viewBox="0 0 240 240" width="200" height="200" xmlns="http://www.w3.org/2000/svg">
<defs><clipPath id="mc"><circle cx="120" cy="120" r="118"/></clipPath></defs>
<g clip-path="url(#mc)">
<circle cx="120" cy="120" r="118" fill="#0b1f2c"/>
<circle cx="120" cy="120" r="108" fill="none" stroke="#2c5a70" stroke-width="2"/>
<g font-family="DejaVu Sans Mono, monospace" fill="#e5fff5">
<text x="120" y="70" text-anchor="middle" font-size="13" fill="#7fd3ff">UUEE 101030Z</text>
<text x="120" y="92" text-anchor="middle" font-size="13">27008KT 9999</text>
<text x="120" y="114" text-anchor="middle" font-size="13">SCT040 BKN080</text>
<text x="120" y="142" text-anchor="middle" font-size="26" font-weight="bold" fill="#ffd27a">12/03</text>
<text x="120" y="172" text-anchor="middle" font-size="14" fill="#7fd3ff">Q1013</text>
<text x="120" y="196" text-anchor="middle" font-size="11" fill="#9dbdaf">метео · QNH</text>
</g></g>
<circle cx="120" cy="120" r="118" fill="none" stroke="#2f7a5f" stroke-width="3"/>
</svg><figcaption><b>Weather: METAR.</b> METAR-style string, temperature and QNH pressure.</figcaption></figure>
</div>

<div class="figs">
<figure><div class="mock"><div class="bar">Настройки часов <span>RU | EN</span></div><div class="body">
<div class="card"><h4>Стили часов</h4>
<div class="small">Отметьте стили, которые переключает кнопка, и время показа каждого.</div>
<div class="ck">☑ Авиагоризонт · 15 с</div>
<div class="ck">☑ Высотомер · 15 с</div>
<div class="ck">☑ Гирокомпас · 15 с</div>
<div class="ck">☑ Хронограф · 15 с</div>
<div class="ck">☑ ILS / глиссада · 15 с</div>
<div class="ck">☑ Транспондер · 15 с</div>
<div class="ck">☑ TERRAIN · 15 с</div>
<div class="ck">☐ Погода: ветер</div>
<div class="ck">☐ Погода: метео</div>
<div class="ck">☐ Метеостанция</div>
<div class="ck">☑ Минимал · 15 с</div>
<div class="ck">☑ Тёплый · 15 с</div>
<div class="ck">☑ Ночной · 15 с</div></div>
<div class="card"><h4>Симуляция приборов</h4>
<div class="ck">☑ Плавное движение авиагоризонта</div>
<div class="ck">☑ Вращение шкалы гирокомпаса</div>
<div class="lbl">Часовой пояс относительно UTC</div><div class="inp">+7</div>
<div class="btn">Включить часы</div></div>
</div></div><figcaption><b>Clock settings.</b> Which styles the button switches and the display time for each.</figcaption></figure>
</div>

<h2>11. Time and synchronization</h2>
<p>The clock takes the time from the internet via NTP. The "Clock settings" page provides:</p>
<ul>
<li>the <b>"Sync with browser"</b> button — sends the device the current time and time zone of the phone or computer that has the page open. It also works when you are connected directly to the <b>RADAR</b> access point;</li>
<li>a manual time zone relative to UTC;</li>
<li>the NTP server address, by default <code>pool.ntp.org</code>; the reset button brings back the default;</li>
<li>the time sync status.</li>
</ul>
<p>After power-on the clock first shows a fallback time of <b>11:11, 1 January 2026</b> in the selected time zone. It runs like a normal clock until confirmed NTP time arrives or you press "Sync with browser". After that the date and time are corrected automatically.</p>
<div class="warn">If sync fails, check the home network connection and access to NTP servers. In <b>RADAR</b> access point mode without internet, NTP may be unavailable — use the "Sync with browser" button instead.</div>

<h2>12. Network and IP address</h2>
<p>The "Network and IP address" page is at the bottom of the "Device configuration" page.</p>
<table>
<tr><th>Mode</th><th>When to use</th></tr>
<tr><td>DHCP</td><td>The usual choice: the router assigns the address.</td></tr>
<tr><td>Static IP</td><td>Use it if the address must stay fixed. Enter the device IP, router gateway, subnet mask, DNS 1 and DNS 2.</td></tr>
</table>
<div class="warn">Before saving a static address make sure it is in the router's subnet and not used by another device. If the address is wrong, connect to <b>RADAR</b>, open <code>http://192.168.4.1</code> and switch back to DHCP.</div>

<h2>13. Configuration: backup, restore, reset</h2>
<p>The "Device configuration" page contains:</p>
<ul>
<li><b>Save configuration</b> — downloads a JSON file with the current settings.</li>
<li><b>Load configuration</b> — choose a previously saved file. Current settings are replaced.</li>
<li><b>Reset settings</b> — deletes the saved Wi-Fi, radar, clock and source settings. Only after confirmation.</li>
<li><b>Device information</b> — version, memory, network status.</li>
</ul>
<div class="box">The backup file does not contain the Wi-Fi password, OpenSky Client ID and Client Secret, API tokens or weather keys. After restoring, enter or check them again. Keep the OpenSky credentials.json file separately.</div>

<h2>14. Security</h2>
<ul>
<li>The default password of the <b>RADAR</b> access point (<b>11223344</b>) is publicly known. The access point is available only until the home network connects and for 10 minutes after startup if the network is connected, so do not leave the device with an open access point where strangers can connect.</li>
<li>Do not publish the Client Secret, tokens and API keys in public repositories, screenshots or messages. If a secret becomes public, revoke it on the service's website and create a new one.</li>
<li>Do not expose the device address to the internet: the settings pages are designed for the home network.</li>
<li>When moving the device, save the configuration and enter the keys again at the new place.</li>
</ul>

<h2>15. If something does not work</h2>
<table>
<tr><th>Symptom</th><th>What to check</th></tr>
<tr><td>The web interface does not open</td><td>Phone and device on the same network; the address starts with <code>http://</code>, not <code>https://</code>; the current IP from the startup screen; without a home network — the <b>RADAR</b> access point.</td></tr>
<tr><td>The device shows "CONNECT TO RADAR"</td><td>Check the network name and password, signal strength, and that the network works on 2.4 GHz. After a failure the device returns to the <b>RADAR</b> access point.</td></tr>
<tr><td>No aircraft</td><td>Status and diagnostics on the Data sources page; at least one source enabled; Wi-Fi connection.</td></tr>
<tr><td>No weather</td><td>The "Weather for clocks" block shows the reason. Check the key and the chosen provider. NOAA needs an airport from the list.</td></tr>
<tr><td>Wrong time</td><td>Check NTP and the time zone; without internet press "Sync with browser".</td></tr>
<tr><td>The button behaves strangely</td><td>Short and long presses differ by hold time. To switch between radar and clock, hold for about 3 seconds.</td></tr>
<tr><td>Need to start over</td><td>"Device configuration" → "Reset settings" and confirm. Then set up Wi-Fi again.</td></tr>
</table>
<p>If the problem remains, save the configuration and write to the channel or contact listed below.</p>

<h2>16. Quick start (English)</h2>
<ol>
<li>Power the device via USB. If home Wi-Fi is unavailable, connect to the <b>RADAR</b> network (default password 11223344) and open <code>http://192.168.4.1</code>.</li>
<li>Choose your home Wi-Fi network, enter its password and save. The device restarts and connects.</li>
<li>Short press: next radar scale or next clock style. Hold about 3 seconds: switch radar/clock.</li>
<li>Data sources: enable the ones you want. OpenSky needs a Client ID and Secret from opensky-network.org (API Clients). Flightradar24 needs a paid API subscription and a token.</li>
<li>Weather: choose a provider under Sources → Weather provider settings. Open-Meteo and NOAA METAR need no key. OpenWeatherMap and WeatherStack need a free key.</li>
<li>Backup: download the JSON configuration from the Device configuration page. The Wi-Fi password and API keys are not included.</li>
</ol>

<hr>
<p class="small">Service addresses and terms of use may change. Check current details on the official websites before registering.<br>
Device channel: https://t.me/FLIGHT_RADAR_D_CLOCK<br>
Questions: https://t.me/dvynsk<br>
Information about the software and rights — on the device page: http://&lt;device IP&gt;/volpert</p>
<h2>17. Addendum</h2>
<ul>
<li><b>Speed filter.</b> In the "Filtering" block on the "Sources" page, set a speed in km/h: aircraft at or below it are hidden. Default 0 hides only stationary aircraft. Allowed range 0–300. Aircraft with unknown speed are not hidden.</li>
<li><b>Callsign labels.</b> In the same block, set how many labels to show, from 1 to 12; default 5. The nearest visible aircraft are labelled; aircraft hidden by filters do not take a label slot.</li>
<li><b>Position freshness.</b> An aircraft is shown while its position is not older than 180 seconds. Older positions are not drawn.</li>
<li><b>Auto-scale.</b> Counts only visible aircraft. If there are none for more than one minute, the scale is increased by one step, but not beyond 400 km.</li>
<li><b>FR24 Standard API polling interval.</b> No more than one request every 5 seconds; a smaller value is not accepted in the form.</li>
<li><b>Saving filter settings.</b> The ground checkbox and filter fields are saved together with the other source settings.</li>
</ul>

<h2 class="pb">Appendix A. Connecting the board and the display</h2>
<p>You need an ESP32-C3 Super Mini board, a round GC9A01 240×240 display with an SPI interface, and wires. The USB cable must carry data, not only power.</p>
<table><tr><th>Display</th><th>ESP32-C3 board</th><th>Purpose</th></tr>
<tr><td>VCC</td><td>3V3</td><td>display power</td></tr>
<tr><td>GND</td><td>GND</td><td>common ground</td></tr>
<tr><td>SCL (SCLK)</td><td>GPIO4</td><td>SPI clock</td></tr>
<tr><td>SDA (MOSI)</td><td>GPIO3</td><td>data to the display</td></tr>
<tr><td>DC</td><td>GPIO10</td><td>data/command select</td></tr>
<tr><td>CS</td><td>GPIO1</td><td>display select on the bus</td></tr>
<tr><td>RST</td><td>GPIO0</td><td>display reset</td></tr>
<tr><td>BL</td><td>3V3</td><td>backlight</td></tr></table>
<ul>
<li>Signal lines (SCL, SDA, DC, CS, RST) run at 3.3 V. The ESP32-C3 outputs are also 3.3 V, so do not feed 5 V into them.</li>
<li>If the display module is marked 5V or has a regulator on its power input, check the connection against the module documentation. The signal lines still stay at 3.3 V.</li>
<li>The control button is the BOOT button on the board itself (GPIO9). No separate wiring is needed.</li>
<li>MISO is not used; do not connect it to the display.</li>
</ul>
)HTML";

// Служебная страница: открывается по адресу /volpert, в документации не описана.
// Тексты берутся из начала config.h.
String makeVolpertPage() {
  String h = "<!doctype html><html lang=\"ru\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>Flight Radar-D &amp; Clock</title>";
  h += "<style>body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}main{max-width:620px;margin:auto;padding:18px}h1{font-size:22px;color:#65ffb4}p{line-height:1.5}a{color:#83dfff}</style></head><body><main>";
  h += "<h1>Flight Radar-D &amp; Clock</h1>";
  h += String("<p>") + SERVICE_AUTHOR_LINE + "</p>";
  h += String("<p>") + SERVICE_RIGHTS_LINE + "</p>";
  h += String("<p>") + SERVICE_CHANGES_LINE + "</p>";
  h += "<p>" + tr("Серийный номер", "Serial number") + ": <b>" + deviceSerial() + "</b> · mDNS: <b>http://" + mdnsHostName() + ".local</b></p>";
  h += String("<p>Связь: <a href=\"") + SERVICE_CONTACT_URL + "\" target=\"_blank\" rel=\"noopener\">t.me/dvynsk</a><br>Канал: <a href=\"" + SERVICE_CHANNEL_URL + "\" target=\"_blank\" rel=\"noopener\">t.me/FLIGHT_RADAR_D_CLOCK</a></p>";
  h += "</main></body></html>";
  return h;
}

void handleVolpertPage() {
  server.send(200, "text/html; charset=utf-8", makeVolpertPage());
}

// Потоковая отправка инструкции: не создаём одну большую динамическую String.
void sendInstructionData(const char* data, size_t length) {
  const size_t chunkSize = 1024;
  for (size_t offset = 0; offset < length; offset += chunkSize) {
    const size_t count = (length - offset > chunkSize) ? chunkSize : (length - offset);
    server.sendContent(data + offset, count);
    delay(0);
  }
}

void handleInstructionPage() {
  const bool forDownload = server.hasArg("download");
  if (forDownload) {
    server.sendHeader("Content-Disposition", "attachment; filename=\"Flight_Radar_D_Clock_instruction.html\"");
  }
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html; charset=utf-8", "");

  String head = "<!doctype html><html lang=\"";
  head += (cfgLang == 1) ? "en" : "ru";
  head += "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>Flight Radar-D &amp; Clock — ";
  head += tr("инструкция", "instructions");
  head += "</title>";
  head += R"CSS(<style>
:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#07120f;color:#e5fff5;font:16px system-ui,sans-serif}
main{max-width:620px;margin:auto;padding:18px}h1{font-size:25px;color:#65ffb4;margin:8px 0}h2{font-size:18px;color:#65ffb4;margin:20px 0 6px}
p,li{line-height:1.45}ol,ul{padding-left:22px}.small{font-size:13px;color:#9fd8bf}
h3{font-size:16px;color:#65ffb4;margin:14px 0 6px}code{background:#0d2a20;padding:1px 5px;border-radius:4px}.box{background:#0d2a20;border-radius:10px;padding:10px 14px;margin:10px 0}.warn{background:#2a2410;border-radius:10px;padding:10px 14px;margin:10px 0}table{border-collapse:collapse;width:100%;font-size:14px;margin:8px 0}td,th{border:1px solid #2a5a48;padding:5px 7px;text-align:left;vertical-align:top}th{background:#0d2a20}nav{display:none}
.btn{display:inline-block;padding:9px 14px;background:#1d5c45;color:#e5fff5;border-radius:8px;text-decoration:none;margin:4px 6px 4px 0;border:0;font:inherit;cursor:pointer}
@media print{.small{color:#333}body{background:#fff;color:#000;font-size:12pt}main{max-width:none;padding:0}h1,h2,h3{color:#000}.box,.warn{background:#f2f2f2;color:#000}th{background:#eee}td,th{border-color:#999}code{background:#eee}table{break-inside:auto}.noprint{display:none!important}h2{break-after:avoid}li,p{break-inside:avoid}}
figure{margin:0;text-align:center;break-inside:avoid;max-width:210px}figure svg{display:block;margin:0 auto}figcaption{font-size:13px;color:#9fd8bf;margin-top:4px}.figs{display:flex;justify-content:center;gap:14px;margin:8px 0 10px;flex-wrap:wrap}table{border-collapse:collapse;width:100%;font-size:14px}td,th{border:1px solid #2f7a5f;padding:4px 6px;text-align:left;vertical-align:top}th{background:#0d2a20}
.mock{width:262px;margin:6pt auto 4pt;border:1px solid #2f7a5f;border-radius:12px;background:#07120f;color:#e5fff5;overflow:hidden;font:8.5pt/1.35 "DejaVu Sans",Arial,sans-serif}.mock .bar{background:#0c1c16;padding:6px 10px;color:#65ffb4;font-weight:bold;display:flex;justify-content:space-between}.mock .bar span{color:#bdebd6;font-weight:normal}.mock .body{padding:8px 10px 10px}.mock .card{background:#10251e;border:1px solid #285541;border-radius:8px;padding:7px 8px;margin:6px 0}.mock .card h4{margin:0 0 4px;font-size:9pt;color:#e5fff5}.mock .lbl{color:#bdebd6;font-size:7.5pt;margin:4px 0 1px}.mock .inp{background:#06150f;border:1px solid #477b63;border-radius:5px;padding:3px 6px;color:#fff;font-size:8pt}.mock .row{display:flex;justify-content:space-between;border-top:1px solid #244333;padding:3px 0;font-size:7.8pt}.mock .row b{color:#65ffb4;font-weight:bold}.mock .btn{background:#ff9b32;color:#1b1206;border-radius:6px;text-align:center;font-weight:bold;padding:5px;margin-top:6px;font-size:8.5pt}.mock .ck{font-size:8pt;margin:3px 0}.mock .stat{font-size:7.5pt;color:#e5fff5}.mock .stat i{font-style:normal;color:#65ffb4}.mock .small{color:#9dbdaf;font-size:7pt}
</style></head><body><main>)CSS";
  if (!forDownload) {
    head += "<div class=\"noprint\"><a class=\"btn\" href=\"/\">";
    head += tr("← Назад к радару", "← Back to radar");
    head += "</a><a class=\"btn\" href=\"/instruction?download=1\">";
    head += tr("Скачать файл", "Download file");
    head += "</a><button class=\"btn\" onclick=\"window.print()\">";
    head += tr("Печать", "Print");
    head += "</button></div>";
  }
  server.sendContent(head);
  if (cfgLang == 1) sendInstructionData(INSTRUCTION_EN, sizeof(INSTRUCTION_EN) - 1);
  else sendInstructionData(INSTRUCTION_RU, sizeof(INSTRUCTION_RU) - 1);
  server.sendContent("</main></body></html>");
}

// Код погоды WMO → короткое обозначение в стиле METAR.
const char* wxCodeText(int code) {
  if (code < 0) return "NO WX";
  if (code == 0) return "CLR";
  if (code == 1) return "FEW";
  if (code == 2) return "SCT";
  if (code == 3) return "OVC";
  if (code == 45 || code == 48) return "FG";
  if (code >= 51 && code <= 57) return "DZ";
  if (code >= 61 && code <= 67) return "RA";
  if (code >= 71 && code <= 77) return "SN";
  if (code >= 80 && code <= 82) return "SHRA";
  if (code >= 85 && code <= 86) return "SHSN";
  if (code >= 95) return "TS";
  return "---";
}

// Ветер: неподвижная роза с севером вверху и стрелка, острие которой указывает, откуда дует ветер.
void paintWind(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 116, C_GRAY);
  g.drawCircle(CX, lcy, 107, C_WHITE);
  for (int i = 0; i < 36; ++i) {
    const float a = i * 10.0f * PI / 180.0f;
    const bool major = (i % 3 == 0);
    g.drawLine(CX + (int)(sinf(a) * (major ? 94 : 100)), lcy - (int)(cosf(a) * (major ? 94 : 100)),
               CX + (int)(sinf(a) * 105), lcy - (int)(cosf(a) * 105), major ? C_GREEN : C_DARKGRN);
  }
  g.setTextDatum(textdatum_t::middle_center);
  g.setFont(&fonts::Font2);
  g.setTextColor(C_WHITE, C_BG);
  g.drawString("N", CX, lcy - 78);
  g.drawString("E", CX + 78, lcy);
  g.drawString("S", CX, lcy + 78);
  g.drawString("W", CX - 78, lcy);
  if (c.wxOk) bandTaperHand(g, yOff, CX, CY, c.wdir, 84, 20, 6, C_CYAN);
  char buf[16];
  g.setFont(&fonts::Font0);
  g.setTextColor(C_GRAY, C_BG);
  g.drawString("WIND", CX, lcy - 44);
  g.setFont(&fonts::Font4);
  g.setTextColor(C_WHITE, C_BG);
  if (c.wxOk) {
    const float spd = (cfgLabelUnits == 1) ? c.wspd / 1.852f : c.wspd;
    snprintf(buf, sizeof(buf), "%d", (int)lroundf(spd));
  } else {
    snprintf(buf, sizeof(buf), "--");
  }
  g.drawString(buf, CX, lcy - 14);
  g.setFont(&fonts::Font0);
  g.setTextColor(C_GRAY, C_BG);
  g.drawString((cfgLabelUnits == 1) ? "KT" : "KM/H", CX, lcy + 8);
  g.setFont(&fonts::Font2);
  g.setTextColor(C_CYAN, C_BG);
  if (c.timeOk) snprintf(buf, sizeof(buf), "%02d:%02d", c.hh, c.mm);
  else snprintf(buf, sizeof(buf), "--:--");
  g.drawString(buf, CX, lcy + 60);
  g.setFont(nullptr);
}

// Метео: шкала температуры наружного воздуха (OAT) от -30 до +40 °C, указатель, окно QNH
// как подшкала высотомера, код погоды в стиле METAR и время.
void paintMeteo(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 116, C_GRAY);
  g.drawCircle(CX, lcy, 107, C_WHITE);
  // Дуга от -120° до +120°: -30 °C слева, +40 °C справа.
  for (int t = -30; t <= 40; t += 5) {
    const float a = (-120.0f + (t + 30) * (240.0f / 70.0f)) * PI / 180.0f;
    const bool major = (t % 10 == 0);
    const int r1 = major ? 92 : 98;
    const uint16_t col = (t < 0) ? C_CYAN : ((t <= 25) ? C_GREEN : C_ORANGE);
    g.drawLine(CX + (int)(sinf(a) * r1), lcy - (int)(cosf(a) * r1),
               CX + (int)(sinf(a) * 105), lcy - (int)(cosf(a) * 105), col);
  }
  if (c.wxOk) {
    const float t = constrain(c.oat, -30.0f, 40.0f);
    const float a = (-120.0f + (t + 30.0f) * (240.0f / 70.0f)) * PI / 180.0f;
    const float sn = sinf(a), cs = cosf(a);
    const float tipX = CX + sn * 88.0f, tipY = lcy - cs * 88.0f;
    const float baseX = CX + sn * 104.0f, baseY = lcy - cs * 104.0f;
    const float px = cs * 5.0f, py = sn * 5.0f;
    g.fillTriangle((int)lroundf(tipX), (int)lroundf(tipY),
                   (int)lroundf(baseX + px), (int)lroundf(baseY + py),
                   (int)lroundf(baseX - px), (int)lroundf(baseY - py), C_WHITE);
  }
  char buf[16];
  g.setTextDatum(textdatum_t::middle_center);
  g.setFont(&fonts::Font2);
  g.setTextColor(C_CYAN, C_BG);
  if (c.timeOk) snprintf(buf, sizeof(buf), "%02d:%02d", c.hh, c.mm);
  else snprintf(buf, sizeof(buf), "--:--");
  g.drawString(buf, CX, lcy - 66);
  g.setFont(&fonts::Font0);
  g.setTextColor(C_GRAY, C_BG);
  g.drawString("OAT", CX, lcy - 30);
  g.setFont(&fonts::Font4);
  g.setTextColor(C_WHITE, C_BG);
  if (c.wxOk) snprintf(buf, sizeof(buf), "%+d", (int)lroundf(wxTempOut(c.oat)));
  else snprintf(buf, sizeof(buf), "--");
  g.drawString(buf, CX, lcy - 6);
  g.setFont(&fonts::Font0);
  g.setTextColor(C_GRAY, C_BG);
  g.drawString(wxTempUnit(), CX, lcy + 18);
  // Окно QNH.
  g.fillRoundRect(CX - 44, lcy + 34, 88, 22, 4, C_BG);
  g.drawRoundRect(CX - 44, lcy + 34, 88, 22, 4, C_WHITE);
  g.setFont(&fonts::Font2);
  g.setTextColor(C_WHITE, C_BG);
  if (c.wxOk && cfgWxMmHg) snprintf(buf, sizeof(buf), "%d mmHg", (int)lroundf(wxPressOut(c.qnh)));
  else if (c.wxOk) snprintf(buf, sizeof(buf), "QNH %d", (int)lroundf(c.qnh));
  else snprintf(buf, sizeof(buf), "QNH ----");
  g.drawString(buf, CX, lcy + 45);
  // Код погоды.
  g.setTextColor(C_GREEN, C_BG);
  g.drawString(wxCodeText(c.wxOk ? c.wxCode : -1), CX, lcy + 74);
  g.setFont(nullptr);
}

// Метеостанция (стиль 14): время и шесть данных — ветер, температура, влажность, осадки, облачность, давление.
void paintStation(lgfx::LGFXBase& g, int yOff, const FaceCtx& c) {
  const int lcy = CY - yOff;
  g.drawCircle(CX, lcy, 116, C_GRAY);
  g.drawCircle(CX, lcy, 107, C_CYAN);
  g.setTextDatum(textdatum_t::middle_center);
  g.setFont(&fonts::Font2);
  g.setTextColor(C_CYAN);
  g.drawString("METEO", CX, lcy - 92);
  g.setFont(&fonts::Font4);
  g.setTextColor(C_WHITE);
  char tb[12];
  if (c.timeOk) snprintf(tb, sizeof(tb), "%02d:%02d", c.hh, c.mm);
  else snprintf(tb, sizeof(tb), "--:--");
  g.drawString(tb, CX, lcy - 66);
  g.drawFastHLine(CX - 84, lcy - 46, 168, C_DARKGRN);

  char v[6][24];
  if (c.wxOk) {
    const bool avi = (cfgLabelUnits == 1);
    snprintf(v[0], sizeof(v[0]), "%03d/%d %s", (int)lroundf(c.wdir),
             (int)lroundf(avi ? c.wspd * 0.539957f : c.wspd), avi ? "KT" : "KM/H");
    snprintf(v[1], sizeof(v[1]), "%+d %s", (int)lroundf(wxTempOut(c.oat)), wxTempUnit());
    snprintf(v[2], sizeof(v[2]), "%d %%", (int)lroundf(c.hum));
    snprintf(v[3], sizeof(v[3]), "%.1f MM", c.precip);
    snprintf(v[4], sizeof(v[4]), "%d %%", (int)lroundf(c.cloud));
    snprintf(v[5], sizeof(v[5]), "%d %s", (int)lroundf(wxPressOut(c.qnh)), cfgWxMmHg ? "MMHG" : "HPA");
  } else {
    for (int i = 0; i < 6; ++i) snprintf(v[i], sizeof(v[i]), "---");
  }
  static const char* const labels[6] = {"WIND", "TEMP", "HUM", "PRECIP", "CLOUD", "QNH"};
  g.setFont(&fonts::Font2);
  for (int i = 0; i < 6; ++i) {
    const int y = lcy - 34 + i * 18;
    g.setTextDatum(textdatum_t::middle_left);
    g.setTextColor(C_GRAY);
    g.drawString(labels[i], CX - 76, y);
    g.setTextDatum(textdatum_t::middle_right);
    g.setTextColor(C_WHITE);
    g.drawString(v[i], CX + 76, y);
  }
  g.setTextDatum(textdatum_t::middle_center);
  g.setFont(nullptr);
}

void paintFace(lgfx::LGFXBase& g, int yOff, int rs, int re, const FaceCtx& c) {
  g.fillRect(0, rs - yOff, SCREEN_W, re - rs, C_BG);
  if (c.kind == 0) paintHorizon(g, yOff, rs, re, c.bank, c.pitch);
  else if (c.kind == 1) paintAltimeter(g, yOff, c);
  else if (c.kind == 2) paintChronograph(g, yOff, c);
  else if (c.kind == 3) paintIls(g, yOff, c);
  else if (c.kind == 4) paintXpdr(g, yOff, c);
  else if (c.kind == 6) paintGyro(g, yOff, c);
  else if (c.kind == 7) paintWind(g, yOff, c);
  else if (c.kind == 8) paintMeteo(g, yOff, c);
  else if (c.kind == 9) paintStation(g, yOff, c);
  else paintTerrain(g, yOff, c);
}

// Выводит полосы экрана от yStart до yEnd. Если на спрайт не хватило памяти — рисуем напрямую.
void paintBandsFace(int yStart, int yEnd, const FaceCtx& c) {
  if (ensureBandSprite()) {
    for (int y0 = yStart; y0 < yEnd; y0 += BAND_H) {
      paintFace(bandSpr, y0, y0, y0 + BAND_H, c);
      bandSpr.pushSprite(0, y0);
    }
  } else {
    tft.setClipRect(0, yStart, SCREEN_W, yEnd - yStart);
    paintFace(tft, 0, yStart, yEnd, c);
    tft.clearClipRect();
  }
}

// Кадр авиагоризонта: две области выше и ниже панели даты и времени (y 169..220),
// чтобы панель не перерисовывалась на каждом кадре. Каждая полоса выводится целиком.
void drawArtificialHorizon(float bankDeg, float pitchDeg) {
  FaceCtx c;
  memset(&c, 0, sizeof(c));
  c.kind = 0;
  c.bank = bankDeg;
  c.pitch = pitchDeg;
  paintBandsFace(9, 169, c);
  // Под панелью времени — чёрный фон без сектора круга.
  tft.fillRect(0, 221, SCREEN_W, SCREEN_H - 221, 0x0000);
}

// Анимация приборов. Высотомер: лента секунд плывёт непрерывно, цифры минут прокручиваются при смене.
int altCurT[3] = {0, 0, 0};    // показываемое время: часы, минуты, секунды
int altOldT[3] = {0, 0, 0};    // время до последней смены часов/минут
bool altHaveCur = false;
bool altMinAnim = false;       // идёт прокрутка цифр часов/минут
unsigned long altSecStart = 0;      // когда началась текущая секунда
unsigned long altMinAnimStart = 0;
unsigned long altLastFrame = 0;
const unsigned long ALT_ANIM_MS = 350;

// TERRAIN: рельеф ползёт непрерывно, поэтому кадры идут даже между секундами.
int instHH = 0, instMM = 0, instSS = 0;
int instMDay = 0, instMon = 0;
bool instOk = false;
unsigned long terrLastFrame = 0;

// Кадр высотомера: перерисовываются три полосы с окном часов и лентой секунд (y 96..191).
void altimeterAnimFrame() {
  if (!altHaveCur) return;
  unsigned long now = millis();
  if (now - altLastFrame < 40) return;
  altLastFrame = now;
  float f = (float)(now - altSecStart) / 1000.0f;
  if (f > 0.999f) f = 0.999f;
  float p = 1.0f;
  if (altMinAnim) {
    p = (float)(now - altMinAnimStart) / (float)ALT_ANIM_MS;
    if (p >= 1.0f) {
      p = 1.0f;
      altMinAnim = false;
    }
    p = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);   // замедление к концу
  }
  FaceCtx c;
  memset(&c, 0, sizeof(c));
  c.kind = 1;
  c.timeOk = true;
  c.hh = altCurT[0]; c.mm = altCurT[1]; c.ss = altCurT[2];
  c.ohh = altOldT[0]; c.omm = altOldT[1]; c.oss = altOldT[2];
  c.animP = p;
  c.secFrac = f;
  paintBandsFace(96, 192, c);
}

// Кадр TERRAIN: рельеф ползёт непрерывно, надпись мигает и меняется AGL, поэтому
// между секундами перерисовываются все полосы от надписи TERRAIN до низа (y 32..255).
void terrainFrame() {
  if (!cfgTerrainMove) return;
  unsigned long now = millis();
  if (now - terrLastFrame < 70) return;
  terrLastFrame = now;
  FaceCtx c;
  memset(&c, 0, sizeof(c));
  c.kind = 5;
  c.timeOk = instOk;
  c.hh = instHH; c.mm = instMM; c.ss = instSS;
  c.ms = (uint32_t)now;
  paintBandsFace(32, SCREEN_H + 16, c);
}

// Гирокомпас: кадр полосами раз в 80 мс (~12 кадров/с), только когда включено вращение.
unsigned long gyroLastFrame = 0;
void gyroFrame() {
  if (!cfgGyroMotion) return;
  const unsigned long now = millis();
  if (now - gyroLastFrame < 80) return;
  gyroLastFrame = now;
  FaceCtx c;
  memset(&c, 0, sizeof(c));
  c.kind = 6;
  c.timeOk = instOk;
  c.hh = instHH; c.mm = instMM; c.ss = instSS;
  c.mday = instMDay; c.mon = instMon;
  c.heading = gyroHeadingNow();
  paintBandsFace(0, SCREEN_H, c);
}

// Глиссада: кадр полосами раз в 80 мс, только когда включено движение.
unsigned long ilsLastFrame = 0;
void ilsFrame() {
  if (!cfgIlsMove) return;
  const unsigned long now = millis();
  if (now - ilsLastFrame < 80) return;
  ilsLastFrame = now;
  FaceCtx c;
  memset(&c, 0, sizeof(c));
  c.kind = 3;
  c.timeOk = instOk;
  c.hh = instHH; c.mm = instMM; c.ss = instSS;
  c.ms = (uint32_t)now;
  paintBandsFace(0, SCREEN_H, c);
}

void instrumentFrame() {
  if (cfgClockStyle == 4) altimeterAnimFrame();
  else if (cfgClockStyle == 5) gyroFrame();
  else if (cfgClockStyle == 8) ilsFrame();
  else if (cfgClockStyle == 10) terrainFrame();
}

// Какой циферблат рисует стиль часов.
int faceKindForStyle(int s) {
  if (s == 4) return 1;    // высотомер
  if (s == 5) return 6;    // гирокомпас
  if (s == 6) return 2;    // хронограф
  if (s == 8) return 3;    // глиссада ILS
  if (s == 9) return 4;    // транспондер
  if (s == 11) return 7;   // погода: ветер
  if (s == 12) return 8;   // погода: метео
  if (s == 13) return 9;   // метеостанция
  return 5;                // TERRAIN
}

// Кадр приборного стиля целиком (раз в секунду).
void drawInstrumentFace(bool ok, const struct tm& t) {
  FaceCtx c;
  memset(&c, 0, sizeof(c));
  c.kind = faceKindForStyle(cfgClockStyle);
  c.timeOk = ok;
  c.ms = (uint32_t)millis();
  c.heading = gyroHeadingNow();
  c.wxOk = wxData.ok;
  c.wdir = wxData.windFromDeg;
  c.wspd = wxData.windKmh;
  c.oat = wxData.tempC;
  c.qnh = wxData.qnhHpa;
  c.wxCode = wxData.code;
  c.hum = wxData.humidity;
  c.precip = wxData.precipMm;
  c.cloud = wxData.cloudPct;
  if (ok) {
    c.hh = t.tm_hour;
    c.mm = t.tm_min;
    c.ss = t.tm_sec;
    c.wday = t.tm_wday;
    c.mday = t.tm_mday;
    c.mon = t.tm_mon;
  }
  instOk = ok;
  instHH = c.hh; instMM = c.mm; instSS = c.ss;
  instMDay = c.mday; instMon = c.mon;
  if (c.kind == 1) {
    if (ok) {
      int nt[3] = {t.tm_hour, t.tm_min, t.tm_sec};
      if (altHaveCur) memcpy(altOldT, altCurT, sizeof(altOldT));
      else memcpy(altOldT, nt, sizeof(altOldT));
      memcpy(altCurT, nt, sizeof(altCurT));
      altHaveCur = true;
      altSecStart = millis();
      altLastFrame = altSecStart;
      if (altOldT[0] != nt[0] || altOldT[1] != nt[1]) {
        altMinAnim = true;
        altMinAnimStart = altSecStart;
      }
      c.ohh = altOldT[0]; c.omm = altOldT[1]; c.oss = altOldT[2];
      c.animP = altMinAnim ? 0.0f : 1.0f;
      c.secFrac = 0.0f;
    } else {
      altHaveCur = false;
      altMinAnim = false;
    }
  }
  paintBandsFace(0, SCREEN_H, c);
}

void drawClockStatic(bool clearScreen) {
  staticDirty = true;
  if (!(cfgClockStyle == 3 || isFaceStyle(cfgClockStyle))) releaseBandSprite();
  altHaveCur = false;
  altMinAnim = false;
  instOk = false;
  autoSelectPending = false;
  clockStyleSince = millis();
  if (clearScreen) tft.fillScreen(C_BG);
  if (cfgClockStyle == 0) {
    // Вариант 1: тонкая дорожка кольца, по ней бежит зелёная секундная полоса
    tft.drawCircle(CX, CY, 116, C_DARKGRN);
  } else if (cfgClockStyle == 1) {
    // Вариант 2 (радар): зелёные риски
    for (int i = 0; i < 60; i++) {
      float a = i * 6.0f * PI / 180.0f;
      int len = (i % 5 == 0) ? 12 : 4;
      tft.drawLine(CX + (int)(sinf(a) * (118 - len)), CY - (int)(cosf(a) * (118 - len)),
                   CX + (int)(sinf(a) * 118), CY - (int)(cosf(a) * 118),
                   (i % 5 == 0) ? C_GREEN : C_DARKGRN);
    }
  } else if (cfgClockStyle == 2) {
    // Вариант 3 (тёплый): оранжевые часовые метки, серые минутные
    for (int i = 0; i < 60; i++) {
      float a = i * 6.0f * PI / 180.0f;
      int len = (i % 5 == 0) ? 14 : 4;
      tft.drawLine(CX + (int)(sinf(a) * (118 - len)), CY - (int)(cosf(a) * (118 - len)),
                   CX + (int)(sinf(a) * 118), CY - (int)(cosf(a) * 118),
                   (i % 5 == 0) ? C_ORANGE : C_GRAY);
    }
  } else if (cfgClockStyle == 3) {
    // Вариант 4 — искусственный авиагоризонт. При запуске нейтральное положение.
    drawArtificialHorizon(0.0f, 0.0f);
    tft.fillRoundRect(CX - 61, 169, 122, 51, C_BG, 8);
    tft.drawRoundRect(CX - 61, 169, 122, 51, C_WHITE, 8);
  } else if (cfgClockStyle == 4) {
    // Вариант 5 — высотомер: весь циферблат рисуется кадрами в updateClock() (drawInstrumentFace).
  } else if (cfgClockStyle == 5) {
    // Вариант 6 — гирокомпас: весь циферблат рисуется кадрами в updateClock() (drawInstrumentFace).
  } else if (cfgClockStyle == 6) {
    // Вариант 7 — бортовой хронограф: весь циферблат рисуется кадрами в updateClock() (drawInstrumentFace).
  } else if (cfgClockStyle >= 8) {
    // Стили 9–11 (ILS, транспондер, TERRAIN) рисуются кадрами в updateClock() (drawInstrumentFace).
  } else {
    // Вариант 8 — ночной прибор, зелёная шкала и приглушённая индикация.
    tft.drawCircle(CX,CY,116,C_DARKGRN); tft.drawCircle(CX,CY,108,C_GREEN);
    for(int i=0;i<60;i++){float a=i*6.0f*PI/180.0f;int r=(i%5==0)?94:101;tft.drawLine(CX+(int)(sinf(a)*r),CY-(int)(cosf(a)*r),CX+(int)(sinf(a)*107),CY-(int)(cosf(a)*107),(i%5==0)?C_GREEN:C_DARKGRN);}
    tft.setTextDatum(textdatum_t::middle_center);tft.setTextColor(C_GREEN,C_BG);tft.setFont(&fonts::Font2);
    tft.drawString("12",CX,CY-82);tft.drawString("3",CX+82,CY);tft.drawString("6",CX,CY+83);tft.drawString("9",CX-82,CY);tft.setFont(nullptr);
  }
  if (clearScreen) {
    clkLastSec = -1;
    clkLastKey = -1;
    clkLastYday = -1;
  }
}

// Сегмент кольца для секунды sec (вариант 1).
void ringSegment(int sec, uint16_t color) {
  float a0 = sec * 6.0f * PI / 180.0f;
  float a1 = (sec + 1) * 6.0f * PI / 180.0f;
  for (int r = 111; r <= 114; r++) {
    tft.drawLine(CX + (int)(sinf(a0) * r), CY - (int)(cosf(a0) * r),
                 CX + (int)(sinf(a1) * r), CY - (int)(cosf(a1) * r), color);
  }
}

void clearRing() {
  for (int s = 0; s < 60; s++) ringSegment(s, C_BG);
}

// Стрелка секунд — только в кольце (r 80..104), чтобы не задевать текст в центре (вариант 2).
void drawSecondHand(int sec, uint16_t color) {
  float a = sec * 6.0f * PI / 180.0f;
  tft.drawLine(CX + (int)(sinf(a) * 80), CY - (int)(cosf(a) * 80),
               CX + (int)(sinf(a) * 104), CY - (int)(cosf(a) * 104), color);
}

void drawClockTime(bool ok, const struct tm& t) {
  // Приборные стили (высотомер, хронограф, ILS, транспондер, TERRAIN) рисуют время сами.
  if (isFaceStyle(cfgClockStyle)) return;
  if (cfgClockStyle == 7) tft.fillRect(CX - 86, CY - 25, 172, 50, C_BG);
  else if (cfgClockStyle == 3) tft.fillRoundRect(CX - 57, 174, 114, 27, C_BG, 5);
  else if (cfgClockStyle == 5) tft.fillRect(CX - 55, CY - 15, 110, 30, C_BG);
  else if (cfgClockStyle != 7) tft.fillRect(CX - 66, CY - 40, 132, 56, C_BG);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setFont(cfgClockStyle == 7 ? &fonts::Font6 : ((cfgClockStyle == 3 || cfgClockStyle >= 4) ? &fonts::Font4 : &fonts::Font7));
  if (cfgClockStyle == 7) tft.setTextColor(clockTimeColor());
  else tft.setTextColor(clockTimeColor(), C_BG);
  char hm[8];
  if (ok) snprintf(hm, sizeof(hm), "%02d:%02d", t.tm_hour, t.tm_min);
  else snprintf(hm, sizeof(hm), "--:--");
  int timeY = cfgClockStyle == 3 ? 187 : ((cfgClockStyle == 5 || cfgClockStyle == 7) ? CY : CY - 12);
  tft.drawString(hm, CX, timeY);
  tft.setFont(nullptr);
}

void drawClockDate(bool ok, const struct tm& t) {
  // Приборные стили дату не показывают или рисуют сами.
  if (isFaceStyle(cfgClockStyle)) return;
  if (cfgClockStyle == 3) tft.fillRoundRect(CX - 57, 201, 114, 17, C_BG, 4);
  else if (cfgClockStyle == 5 || cfgClockStyle == 6) { /* no background wipe over instrument markings */ }
  else if (cfgClockStyle == 7) { /* ночной циферблат без цветной подложки */ }
  else tft.fillRect(CX - 90, CY + 40, 180, 22, C_BG);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setFont(&fonts::lgfxJapanGothic_16);
  uint16_t dateColor = (cfgClockStyle >= 4 && cfgClockStyle <= 6) ? 0xC618 : clockLabelColor(); // ночной вариант остаётся однотонно зелёным
  if (cfgClockStyle == 7) tft.setTextColor(dateColor);
  else tft.setTextColor(dateColor, C_BG);
  if (ok) {
    static const char* DAYS_RU[] = {"Вс", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"};
    static const char* DAYS_EN[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* MON_RU[] = {"янв", "фев", "мар", "апр", "май", "июн", "июл", "авг", "сен", "окт", "ноя", "дек"};
    static const char* MON_EN[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char line[40];
    if (cfgLang == 1)
      snprintf(line, sizeof(line), "%s  %d %s", DAYS_EN[t.tm_wday], t.tm_mday, MON_EN[t.tm_mon]);
    else
      snprintf(line, sizeof(line), "%s  %d %s", DAYS_RU[t.tm_wday], t.tm_mday, MON_RU[t.tm_mon]);
    int dateY = cfgClockStyle == 3 ? 209 : (cfgClockStyle == 6 ? CY - 77 : (cfgClockStyle == 5 ? CY + 42 : CY + 50));
    tft.drawString(toUpperRu(String(line)), CX, dateY);
  } else {
    int dateY = cfgClockStyle == 3 ? 209 : (cfgClockStyle == 6 ? CY - 77 : (cfgClockStyle == 5 ? CY + 42 : CY + 50));
    tft.drawString(toUpperRu(tr("Нет времени", "No time sync")), CX, dateY);
  }
  tft.setFont(nullptr);
}

// Вызывается часто (из loop): меняет только то, что изменилось.
void updateClock() {
  if (autoSelectPending) {
    // На экране картинка выбора «АВТО»: пока не истекло время, часы не рисуем.
    if (millis() - autoSelectAt < AUTO_SELECT_MS) return;
    commitAutoSelect();
  }
  if (clockMode) {
    autoRotateClock();
    instrumentFrame();
  }
  // Плавная демонстрационная работа авиагоризонта (~12,5 кадров/с).
  // При выключенной симуляции оставляем положение 0°/0° неподвижным.
  if (clockMode && cfgClockStyle == 3 && cfgHorizonMotion) {
    static unsigned long lastHorizonFrame = 0;
    unsigned long nowMs = millis();
    if (nowMs - lastHorizonFrame >= 80) {
      lastHorizonFrame = nowMs;
      float bank = 0.0f, pitch = 0.0f;
      if (cfgHorizonMotion) {
        float tsec = nowMs / 1000.0f;
        bank = 18.0f * sinf(tsec * 0.72f) + 5.0f * sinf(tsec * 1.9f);
        pitch = 8.0f * sinf(tsec * 0.48f + 0.7f) + 2.5f * sinf(tsec * 1.3f);
      }
      drawArtificialHorizon(bank, pitch);
    }
  }
  struct tm t;
  bool ok = getLocalTime(&t, 20);
  if (!ok) {
    if (clkLastKey != -2) {
      drawClockTime(false, t);
      drawClockDate(false, t);
      if (isFaceStyle(cfgClockStyle)) drawInstrumentFace(false, t);
      clkLastKey = -2;
      clkLastSec = -1;
    }
    return;
  }
  int key = t.tm_hour * 60 + t.tm_min;
  if (key != clkLastKey) {
    drawClockTime(true, t);
    clkLastKey = key;
  }
  if (t.tm_yday != clkLastYday) {
    drawClockDate(true, t);
    clkLastYday = t.tm_yday;
  }
  if (t.tm_sec != clkLastSec) {
    if (isFaceStyle(cfgClockStyle)) {
      // Приборные стили: весь циферблат с новыми стрелками собирается полосами в спрайте
      // и выводится одним блоком. Ничего не стирается — нет следов и мерцания.
      drawInstrumentFace(true, t);
    } else if (cfgClockStyle == 0) {
      if (t.tm_sec == 0) clearRing();
      ringSegment(t.tm_sec, C_GREEN);
    } else if (cfgClockStyle == 1) {
      if (clkLastSec >= 0) drawSecondHand(clkLastSec, C_BG);
      drawSecondHand(t.tm_sec, C_CYAN);
    } else if (cfgClockStyle == 3) {
      // Авиагоризонт статичный по секундам: гуляющих точек и маркеров нет.
    } else if (cfgClockStyle == 5) {
      // Гирокомпас: вместо секундной стрелки вращается вся шкала.
    } else if (cfgClockStyle == 7) {
      // Ночной вариант: не перерисовываем весь циферблат каждую секунду — это вызывало мерцание.
      // Стираем только старую точку и восстанавливаем короткий участок зелёной риски под ней.
      if (clkLastSec >= 0) {
        float pa = clkLastSec * 6.0f * PI / 180.0f;
        int x = CX + (int)(sinf(pa) * 100);
        int y = CY - (int)(cosf(pa) * 100);
        tft.fillCircle(x, y, 3, C_BG);
        tft.drawLine(CX + (int)(sinf(pa) * 94), CY - (int)(cosf(pa) * 94),
                     CX + (int)(sinf(pa) * 107), CY - (int)(cosf(pa) * 107),
                     (clkLastSec % 5 == 0) ? C_GREEN : C_DARKGRN);
      }
      float a = t.tm_sec * 6.0f * PI / 180.0f;
      tft.fillCircle(CX + (int)(sinf(a) * 100), CY - (int)(cosf(a) * 100), 3, C_GREEN);
    } else {
      if (clkLastSec >= 0) { float pa=clkLastSec*6.0f*PI/180.0f; tft.fillCircle(CX+(int)(sinf(pa)*100),CY-(int)(cosf(pa)*100),3,C_BG); }
      float a=t.tm_sec*6.0f*PI/180.0f; tft.fillCircle(CX+(int)(sinf(a)*100),CY-(int)(cosf(a)*100),3,C_ORANGE);
    }
    clkLastSec = t.tm_sec;
  }
}

void toggleClockMode() {
  clockMode = !clockMode;
  autoSelectPending = false;
  scaleSelectPending = false;
  scaleSince = millis();
  Serial.println(clockMode ? "Режим часов" : "Режим радара");
  if (clockMode) {
    releaseRadarBandSprite();
    drawClockStatic();
    updateClock();
  } else {
    releaseBandSprite();
    drawRadarScreen(true);
    lastUpdate = 0;  // сразу обновить радар
  }
}

// Разбор нажатий кнопки BOOT: короткое — стиль часов или масштаб радара,
// удержание 3 с — переключение часов и радара. Фронты приходят из прерывания btnIsr().
void handleBootButton() {
  uint32_t now = millis();

  // Страховка: если фронт потерян, синхронизируемся с реальным уровнем кнопки.
  bool level = (digitalRead(RADAR_BOOT_PIN) == LOW);
  if (level != btnDown && now - btnLastEdgeMs > 60) {
    btnLastEdgeMs = now;
    if (level) {
      btnDown = true;
      btnPressMs = now;
      btnLongFired = false;
    } else {
      btnDown = false;
      if (!btnLongFired) {
        if (now - btnPressMs >= 3000) { btnLongPending = true; btnLongFired = true; }
        else if (btnShortPending < 8) btnShortPending = btnShortPending + 1;
      }
    }
  }

  if (btnLongPending) {
    btnLongPending = false;
    __atomic_exchange_n(&btnShortPending, (uint8_t)0, __ATOMIC_SEQ_CST);
    toggleClockMode();
    return;
  }

  if (btnDown && !btnLongFired && now - btnPressMs >= 3000) {
    btnLongFired = true;
    __atomic_exchange_n(&btnShortPending, (uint8_t)0, __ATOMIC_SEQ_CST);
    toggleClockMode();
    return;
  }

  uint8_t n = __atomic_exchange_n(&btnShortPending, (uint8_t)0, __ATOMIC_SEQ_CST);
  if (n > 0) handleShortPress(n > 6 ? 6 : n);
}

// ============================================================
// SETUP
// ============================================================

void setup() {
  Serial.begin(115200);
  delay(1200);

  pinMode(RADAR_BOOT_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(RADAR_BOOT_PIN), btnIsr, CHANGE);

  Serial.println();
  Serial.println("==================================");
  Serial.println("Flight Radar-D & Clock");
  Serial.println("Версия прошивки: " FLIGHT_RADAR_D_CLOCK_FIRMWARE_VERSION);
#if FIRMWARE_MAC_PROTECTION == 0
  uint8_t registrationMac[6] = {};
  if (esp_read_mac(registrationMac, ESP_MAC_WIFI_STA) == ESP_OK) {
    Serial.printf("MAC для индивидуальной прошивки: %02X:%02X:%02X:%02X:%02X:%02X\n",
                  registrationMac[0], registrationMac[1], registrationMac[2],
                  registrationMac[3], registrationMac[4], registrationMac[5]);
  }
#endif
  Serial.printf("Центр: %.6f, %.6f\n", cfgCenterLat, cfgCenterLon);
  Serial.printf("Начальный радиус: %d км\n", currentRangeKm());
  Serial.printf("BOOT GPIO%d initial state: %d\n",
                RADAR_BOOT_PIN, digitalRead(RADAR_BOOT_PIN));
  Serial.println("==================================");
  printDeviceMemoryInfo();

  tft.init();
  tft.setRotation(0);
  tft.setBrightness(200);
  tft.fillScreen(C_BG);

  loadSettings();
  scaleSince = millis();

#if FIRMWARE_MAC_PROTECTION == 1
  if (!firmwareMacAuthorized()) {
    // MAC не совпал: оставляем автономные часы, но сохраняем локальный доступ по AP RADAR.
    firmwareLicenseRestricted = true;
    clockMode = true;
    cfgClockAuto = false;
    clockAutoActive = false;
    if (isWeatherStyle(cfgClockStyle)) cfgClockStyle = 0;
    applyLocalTimezone();
    sntp_set_time_sync_notification_cb(onNtpTimeSync);
    initializeFallbackClockTime();

    apMode = true;
    WiFi.mode(WIFI_AP);
    startRadarAccessPoint(false);
    startWebServer();

    drawClockStatic();
    updateClock();
    Serial.printf("MAC не авторизован: домашний Wi-Fi отключён; локальная сеть RADAR доступна по http://%s\n",
                  WiFi.softAPIP().toString().c_str());
    return;
  }
#endif

  clockMode = (cfgStartMode == 1);
  // Радар рисуем только в режиме радара: при старте в часах он не должен мелькать перед экраном сети.
  if (!clockMode) drawFullBase();
  applyLocalTimezone();
  sntp_set_time_sync_notification_cb(onNtpTimeSync);
  initializeFallbackClockTime();
  if (!clockMode) drawHeaderFooter(lastTrafficCount);
  WiFi.mode(WIFI_AP_STA);
  // RADAR доступна сразу после включения, пока прибор подключается к домашней сети.
  startRadarAccessPoint(false);
  // Старт в часах: часы видны сразу, а не после подключения к Wi-Fi и загрузки самолётов.
  if (clockMode) { drawClockStatic(); updateClock(); }

  if (cfgWifiSsid.length() == 0) {
    apMode = true;
    startRadarAccessPoint(false);
    startWebServer();
    // Экран сети выводит drawBootNetworkInfo() в конце setup(); отдельный кадр мелькал.
    Serial.printf("AP RADAR запущена; пароль: %s; http://192.168.4.1\n", effectiveRadarApPassword());
  } else {
    if (cfgStaticIpEnabled) {
      IPAddress ip, gw, mask, dns1, dns2;
      bool ok = ip.fromString(cfgStaticIp) && gw.fromString(cfgGateway) && mask.fromString(cfgSubnet);
      if (cfgDns1.length()) dns1.fromString(cfgDns1);
      if (cfgDns2.length()) dns2.fromString(cfgDns2);
      if (ok) WiFi.config(ip, gw, mask, dns1, dns2);
    }
    WiFi.begin(cfgWifiSsid.c_str(), cfgWifiPassword.c_str());
    Serial.print("Подключение к домашнему Wi-Fi");
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
      // Пока ждём Wi-Fi, часы продолжают идти (если стартовый режим — часы).
      for (int k = 0; k < 15; k++) { delay(20); if (clockMode) updateClock(); }
      Serial.print(".");
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
      apMode = false;
      startRadarAccessPoint(true); // аварийный доступ ещё 10 минут после подключения
      configTime(cfgTzMin * 60L, 0, cfgNtpServer.c_str(), "time.nist.gov");
      Serial.print("Домашний Wi-Fi, IP: "); Serial.println(WiFi.localIP());
      startWebServer();
      // mDNS: адрес http://radar.local работает в домашней сети, даже если IP поменялся
      String mdnsHost = mdnsHostName();
      Serial.printf("Серийный номер: %s\n", deviceSerial().c_str());
      if (MDNS.begin(mdnsHost.c_str())) {
        MDNS.addService("http", "tcp", 80);
        Serial.printf("mDNS: http://%s.local\n", mdnsHost.c_str());
      } else {
        Serial.println("mDNS: не запущен");
      }
      if (!apiConfigured() && !cfgAdsbFiEnabled && !cfgAirplanesEnabled &&
          !cfgAdsbLolEnabled && !cfgAdsbOneEnabled && !(cfgFr24Enabled && cfgFr24Token.length()) && !(cfgFlyItalyEnabled && cfgFlyItalyKey.length()) && !cfgFr24WebEnabled) {
        apiStatus = "не настроен";
        // Экран сети выводит drawBootNetworkInfo() ниже; отдельный кадр мелькал.
      } else {
        // Опрос самолётов здесь не запускаем: экран сети выводится сразу. Первый опрос делает цикл после заставки (lastUpdate = 0).
        // Do not draw a second "API" label over the radar.
        // Keep the single status source in the web settings page and serial log.
      }
    } else {
      apMode = true;
      WiFi.disconnect();
      startRadarAccessPoint(false); // домашняя сеть недоступна — RADAR не выключаем
      startWebServer();
      // Экран сети выводит drawBootNetworkInfo() ниже; отдельный кадр мелькал.
      Serial.printf("Не удалось подключиться. Запущена точка доступа RADAR; пароль: %s; http://192.168.4.1\n", effectiveRadarApPassword());
    }
  }
  if (clockMode) { drawClockStatic(); updateClock(); }
  bool homeNetworkConnectedAtBoot = !apMode && WiFi.status() == WL_CONNECTED;
  drawBootNetworkInfo();
  bootNetworkSplashActive = true;
  bootNetworkWaitForClock = !homeNetworkConnectedAtBoot;
  // Успешное подключение: обычная 10-секундная заставка.
  // Нет домашнего Wi-Fi: инструкция остаётся 5 минут или до нажатия BOOT.
  bootNetworkSplashUntil = millis() + (bootNetworkWaitForClock ? 300000UL : 10000UL);
  Serial.println("Состояние памяти после запуска и инициализации сети:");
  printDeviceMemoryInfo();
}

// ============================================================
// LOOP
// ============================================================

// Ближайший масштаб меньше текущего. -1 — уже самый мелкий.
int searchPrevIndex() {
  int curKm = currentRangeKm();
  for (int i = RADII_COUNT - 1; i >= 0; i--) {
    if (RADII_KM[i] < curKm) return i;
  }
  return -1;
}

// Смена масштаба автоматикой: перерисовка и повторный запрос данных.
void setRadarRangeAuto(int idx, const char* why) {
  radiusIndex = idx;
  lastPagerSlot = -1;
  scaleSince = millis();
  countScaleStepAt = millis();
  countScaleEmptySince = millis();
  Serial.printf("%s: масштаб %d км\n", why, currentRangeKm());
  if (!clockMode && !apMode) drawRadarScreen(false);
  scaleRefetchAt = millis() + 300;
}

// Автомасштаб по числу самолётов на экране. Больше максимума — масштаб на шаг меньше
// (с паузой между шагами). Нет самолётов минуту — масштаб на шаг больше, до 400 км.
void autoCountScale() {
  static int lastIdx = -2;
  const unsigned long now = millis();
  if (!cfgCountScaleOn || clockMode || apMode || scaleSelectPending || randomSelectPending || scaleAutoActive || cfgTrackSelected) {
    countScaleEmptySince = now;
    lastIdx = radiusIndex;
    return;
  }
  if (radiusIndex != lastIdx) {        // масштаб сменили кнопкой или вручную — отсчёт заново
    lastIdx = radiusIndex;
    countScaleEmptySince = now;
    return;
  }
  bool dataFresh = (lastFetchOkAt != 0) && (now - lastFetchOkAt < 180000UL);
  if (!dataFresh) { countScaleEmptySince = now; return; }
  if (now - countScaleStepAt < COUNT_SCALE_COOLDOWN_MS) return;

  if (lastTrafficCount > cfgCountMax) {
    int pi = searchPrevIndex();
    if (pi < 0) return;                // уже самый мелкий масштаб
    lastIdx = pi;
    setRadarRangeAuto(pi, "Автомасштаб: самолётов больше максимума");
    return;
  }
  if (lastTrafficCount > 0) { countScaleEmptySince = now; return; }
  if (now - countScaleEmptySince < COUNT_SCALE_EMPTY_MS) return;
  int ni = searchNextIndex();
  if (ni < 0) { countScaleEmptySince = now; return; }   // уже 400 км
  lastIdx = ni;
  setRadarRangeAuto(ni, "Автомасштаб: самолётов нет, масштаб увеличен");
}

// Случайный аэропорт: центр радара и погода переходят на случайный аэропорт из списка, масштаб — 50 км.
// Это временно: выбор на главной странице не меняется, после перезагрузки снова включается он.
void pickRandomAirport() {
  const unsigned long now = millis();
  if (!inRandomAirport) preRandomRadiusIndex = radiusIndex;   // масштаб запомним до первого перехода
  inRandomAirport = true;
  lastPagerSlot = RADII_COUNT + 2;             // дальше листание идёт от первого масштаба, в конце — «Домашний»
  int idx = 0;
  for (int tries = 0; tries < 20; tries++) {          // не выбираем тот же аэропорт
    idx = (int)(esp_random() % CAPITAL_AIRPORT_COUNT);
    if (fabs(CAPITAL_AIRPORTS[idx].lat - cfgCenterLat) > 0.001 || fabs(CAPITAL_AIRPORTS[idx].lon - cfgCenterLon) > 0.001) break;
  }
  const CapitalAirport& a = CAPITAL_AIRPORTS[idx];
  cfgCenterLat = a.lat;
  cfgCenterLon = a.lon;
  cfgCity = a.city;
  cfgAirportCode = airportCodeOf(a.airport);
  clearAircraftTrails();
  wxNextFetchAt = 0;                   // погода — по новому аэропорту
  for (int i = 0; i < RADII_COUNT; i++) {  // новый аэропорт начинаем с масштаба 50 км
    if (RADII_KM[i] == 50) { radiusIndex = i; break; }
  }
  countScaleStepAt = now;              // автомасштаб не меняет только что выбранный масштаб сразу
  countScaleEmptySince = now;
  scaleRefetchAt = now + 300;          // данные — по новому центру
  if (!clockMode) drawRadarScreen(true);
  Serial.printf("Случайный аэропорт: %s (%s)\n", a.city, cfgAirportCode.c_str());
}

// Возврат на аэропорт с главной страницы: масштаб — тот, что был до первого перехода. Случайная смена остановлена.
void restoreHomeAirport() {
  const unsigned long now = millis();
  cfgCenterLat = homeCenterLat;
  cfgCenterLon = homeCenterLon;
  cfgCity = homeCity;
  cfgAirportCode = homeAirportCode;
  if (inRandomAirport && preRandomRadiusIndex >= 0) radiusIndex = preRandomRadiusIndex;
  inRandomAirport = false;
  lastPagerSlot = RADII_COUNT + 1;             // дальше листание идёт от первого масштаба, в конце — «Случайный»
  clearAircraftTrails();
  wxNextFetchAt = 0;
  countScaleStepAt = now;
  countScaleEmptySince = now;
  scaleRefetchAt = now + 300;
  if (!clockMode) drawRadarScreen(true);
  Serial.printf("Домашний аэропорт: %s\n", cfgAirportCode.c_str());
}

// Запоминает, остановлена ли случайная смена (выбран домашний), чтобы не сбрасывалось после перезагрузки.
void saveRandomPaused(bool paused) {
  preferences.begin("deskradar", false);
  preferences.putInt("rndpaused", paused ? 1 : 0);
  preferences.end();
}

// Пункт подтверждён (кнопку не нажимали): «Случайный» — меняем аэропорт и запускаем таймер, «Домашний» — возвращаем и останавливаем.
void commitRandomSelect() {
  randomSelectPending = false;
  if (airportPickIsHome) {
    randomPaused = true;
    saveRandomPaused(true);
    randomAptNextAt = 0;
    restoreHomeAirport();
    return;
  }
  if (randomPaused) saveRandomPaused(false);
  randomPaused = false;
  pickRandomAirport();
  randomAptNextAt = millis() + (unsigned long)cfgRandomAptMin * 60000UL;
}

// Таймер случайного аэропорта: раз в cfgRandomAptMin минут.
void randomAirportTick() {
  const unsigned long now = millis();
  if (!cfgRandomAptOn || apMode || randomPaused || cfgTrackSelected) { randomAptNextAt = 0; return; }
  if (randomSelectPending) return;
  const unsigned long period = (unsigned long)cfgRandomAptMin * 60000UL;
  if (randomAptNextAt == 0) { randomAptNextAt = now + period; return; }
  if ((long)(now - randomAptNextAt) < 0) return;
  randomAptNextAt = now + period;
  pickRandomAirport();
}

// Отслеживание выбранного самолёта: виден ли он сейчас на экране (свежая позиция внутри масштаба).
bool trackedAircraftVisible() {
  const int range = currentRangeKm();
  for (int i = 0; i < aircraftCount; i++) {
    const Aircraft& a = aircraft[i];
    if (!aircraftIsSelected(a)) continue;
    if (!aircraftFresh(a)) return false;
    return distanceKm(cfgCenterLat, cfgCenterLon, a.lat, a.lon) <= range;
  }
  return false;
}

// Самолёт ушёл с экрана — масштаб растёт (с паузой между шагами). На 926 км и без самолёта режим выключается.
void autoTrackSelected() {
  if (!cfgTrackSelected || clockMode || apMode || scaleSelectPending || randomSelectPending) return;
  if (cfgSelectedAircraftIcao.length() == 0) return;
  const unsigned long now = millis();
  bool dataFresh = (lastFetchOkAt != 0) && (now - lastFetchOkAt < 180000UL);
  if (!dataFresh) return;
  if (trackedAircraftVisible()) return;
  if (now - countScaleStepAt < COUNT_SCALE_COOLDOWN_MS) return;
  const int cur = currentRangeKm();
  int ni = -1;
  for (int i = 0; i < RADII_COUNT; i++) {
    if (RADII_KM[i] > cur) { ni = i; break; }
  }
  if (ni < 0) {
    cfgTrackSelected = false;
    preferences.begin("deskradar", false);
    preferences.putInt("trksel", 0);
    preferences.end();
    Serial.println("Отслеживание выбранного самолёта выключено: самолёт ушёл с экрана");
    if (!clockMode) drawRadarScreen(true);
    return;
  }
  setRadarRangeAuto(ni, "Отслеживание: самолёт ушёл с экрана, масштаб увеличен");
}

// Чужие самолёты не показываем, пока включено отслеживание выбранного.
bool trackingHides(const char* icao) {
  return cfgTrackSelected && cfgSelectedAircraftIcao.length() > 0 && strcmp(icao, cfgSelectedAircraftIcao.c_str()) != 0;
}
bool trackingHidesAircraft(const Aircraft& a) {
  return cfgTrackSelected && cfgSelectedAircraftIcao.length() > 0 && !aircraftIsSelected(a);
}

// Ночной режим: в заданное время панель гаснет (спящий режим) для выбранного режима (часы/радар), утром включается и экран перерисовывается.
// Нажатие кнопки ночью включает экран на 15 секунд, потом он снова гаснет. Нажатие не передаётся в управление.
void applyNightScreenSchedule() {
  bool isNight = false;
  bool nightOffHere = clockMode ? cfgNightOffClock : cfgNightOffRadar;
  if (nightOffHere) {
    struct tm t;
    if (getLocalTime(&t, 0)) {
      int m = t.tm_hour * 60 + t.tm_min;
      isNight = (cfgNightStartMin > cfgDayStartMin)
                  ? (m >= cfgNightStartMin || m < cfgDayStartMin)
                  : (m >= cfgNightStartMin && m < cfgDayStartMin);
    }
  }
  if (!isNight) nightWakeActive = false;
  if (nightWakeActive && (long)(millis() - nightWakeUntil) >= 0) nightWakeActive = false;
  bool pressNow = btnDown || btnShortPending > 0 || btnLongPending;
  if (isNight && screenSleeping && !nightWakeActive && pressNow) {
    __atomic_exchange_n(&btnShortPending, (uint8_t)0, __ATOMIC_SEQ_CST);
    btnLongPending = false;
    if (btnDown) btnLongFired = true;   // отпускание этого нажатия не считается командой
    nightWakeActive = true;
    nightWakeUntil = millis() + 15000UL;
  }
  bool wantSleep = isNight && !nightWakeActive;
  if (wantSleep == screenSleeping) return;
  screenSleeping = wantSleep;
  if (wantSleep) {
    tft.sleep();
  } else {
    tft.wakeup();
    if (clockMode) drawClockStatic(); else drawRadarScreen(true);
  }
}

// Подтверждение пунктов листания и отложенный показ их экранов. Вызывается из loop и во время сетевых запросов.
void servicePendingSelect() {
  if (!clockMode && scaleSelectPending && millis() - scaleSelectAt >= AUTO_SELECT_MS) commitScaleAuto();
  if (pendingScreenDirty && !clockMode && millis() - pendingScreenAt >= 400 && !buttonEventPending()) {
    pendingScreenDirty = false;
    if (scaleSelectPending) drawScaleAutoScreen();
    else if (randomSelectPending) drawRandomAptScreen(airportPickIsHome);
  }
  if (!clockMode && randomSelectPending && millis() - randomSelectAt >= AIRPORT_SELECT_MS) commitRandomSelect();
}

void loop() {
  if (firmwareLicenseRestricted) {
    // В автономном режиме обслуживаем только локальный HTTP и экран.
    // Никаких STA-подключений, переподключений и внешних API-запросов.
    server.handleClient();
    if (clockMode) updateClock();
    delay(5);
    return;
  }

  applyNightScreenSchedule();
  manageRadarAccessPoint();
  server.handleClient();
  if (bootNetworkSplashActive) {
    if (bootNetworkWaitForClock) {
      bool bootPressed = btnDown || btnShortPending > 0 || digitalRead(RADAR_BOOT_PIN) == LOW;
      if (bootPressed || (long)(millis() - bootNetworkSplashUntil) >= 0) {
        finishNetworkWaitToClock();
        return;
      }
      delay(5);
      return;
    }
    if ((long)(millis() - bootNetworkSplashUntil) < 0) { delay(5); return; }
    bootNetworkSplashActive = false;
    if (clockMode) { drawClockStatic(); updateClock(); }
    else { drawFullBase(); drawHeaderFooter(lastTrafficCount); }
  }
  handleBootButton();

  // Цикл запускается по своему интервалу или когда подошло время OpenSky (он реже, чем 10 с).
  bool openSkyDue = millis() >= srcOpenSky.nextAt && !sourcePaused(srcOpenSky);
  // Погода для часов-приборов: запрос раз в 15 минут (при ошибке — через минуту).
  if (clockMode && isWeatherStyle(cfgClockStyle) && (long)(millis() - wxNextFetchAt) >= 0 && !buttonEventPending()) {
    fetchWeather();
  }
  if (clockMode) updateClock();

  // Выбор «АВТО» подтверждён, если кнопку не нажимали; затем показ масштабов по кругу.
  servicePendingSelect();
  autoRotateScale();
  autoTrackSelected();
  autoCountScale();
  autoSearchRange();
  randomAirportTick();

  // Сохраняем масштаб во flash только после паузы, чтобы быстрые нажатия не блокировались записью.
  if (scalePersistPending && (long)(millis() - scalePersistAt) >= 0 && !buttonEventPending()) {
    preferences.begin("deskradar", false);
    preferences.putInt("radius", cfgDefaultRadiusIndex);
    preferences.putInt("customkm", 0);
    preferences.putInt("scautoact", 0);
    preferences.end();
    scalePersistPending = false;
  }

  // После смены масштаба данные подгружаем, когда нажатия кнопки прекратились.
  if (!clockMode && !apMode && scaleRefetchAt != 0 && millis() >= scaleRefetchAt &&
      WiFi.status() == WL_CONNECTED && !buttonEventPending() && !scaleSelectPending) {
    scaleRefetchAt = 0;
    forceAdsbDue();
    lastUpdate = millis();
    if (!fetchAndDrawFlights()) {
      drawRadarScreen(true);  // повторно выводим сохранённые борта и кадр радара
      drawHeaderFooter(lastTrafficCount);
    }
  }

  if (!clockMode && !apMode && WiFi.status() == WL_CONNECTED && !buttonEventPending() && !scaleSelectPending &&
      (millis() - lastUpdate >= UPDATE_INTERVAL_MS || openSkyDue)) {
    lastUpdate = millis();

    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("Wi-Fi переподключение...");
      WiFi.reconnect();
    } else {
      if (!fetchAndDrawFlights()) {
        // Ошибка API не очищает сохранённые позиции: обновляем кадр радара и анимацию.
        drawRadarScreen(true);
        drawHeaderFooter(lastTrafficCount);
      }
    }
  }

  // Не перерисовываем весь экран каждую секунду: это вызывало заметное
  // мерцание GC9A01. Самолёты обновляются при очередном успешном запросе
  // OpenSky и при смене масштаба.

  delay(5);
}