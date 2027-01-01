#include <Arduino.h>
#include "TemperatureFilter.h"
#include <WiFi.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <FS.h>
#include <SPIFFS.h>
#include <EEPROM.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <U8g2lib.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <WiFiUdp.h>
#include <esp_sntp.h>
#include "ControlTiming.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>  // mDNS для доступа по kotel.local
#include <esp_task_wdt.h>  // Watchdog timer для диагностики
#include <esp_system.h>  // Для получения причины перезагрузки
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_ota_ops.h>
#include <esp_wifi.h>

// Ядро Arduino иначе помечает OTA-слот годным в initArduino(), до setup().
// Пока функция возвращает true, слот остаётся PENDING_VERIFY.
// Загрузчик откатит прошивку, если она перезагрузится до confirmOtaIfHealthy().
extern "C" bool verifyRollbackLater() { return true; }

#ifdef U8X8_HAVE_HW_I2C
#include <Wire.h>
#endif

#define EEPROM_SIZE 5120  // covers FAN_STATS at 4400 (+ margin)
#define EEPROM_MAGIC 0xAA
#define EEPROM_ADDR_MAGIC 0
#define EEPROM_ADDR_AUTO 1
#define EEPROM_ADDR_MQTT 200
#define EEPROM_ADDR_SENSORS 400
#define EEPROM_ADDR_SYSTEM 600
#define EEPROM_ADDR_WIFI 700
#define EEPROM_ADDR_NTP 800
#define EEPROM_ADDR_ML 1000
#define EEPROM_ADDR_RELAY 1100
#define EEPROM_ADDR_COMFORT 1200
#define EEPROM_ADDR_WORKMODE 1300
#define EEPROM_ADDR_UPDATE 1400
#define EEPROM_ADDR_BOOT_COUNT 1500
#define EEPROM_ADDR_BOOT_LOG 1600  // Журнал перезагрузок (50 записей по 32 байта = 1600 байт)
#define BOOT_LOG_MAX_ENTRIES 50
#define BOOT_LOG_ENTRY_SIZE 32  // Размер одной записи
#define EEPROM_ADDR_EVENT_LOG 2000  // Журнал событий (30 записей по 80 байт = 2400 байт)
#define EEPROM_ADDR_FAN_STATS 4400  // Статистика работы вентилятора (около 50 байт)

// Версия прошивки
#define FIRMWARE_VERSION "4.2.65"
#include "EventJournal.h"
#include "OtaResultPolicy.h"
#include "SettingsStore.h"
#define DISCOVERY_UDP_PORT 4210
#define DISCOVERY_BEACON_INTERVAL_MS 1000

// Serial debug logs: off saves ~10–18KB flash (KOTEL_SERIAL_LOG=1 to re-enable)
#ifndef KOTEL_SERIAL_LOG
#define KOTEL_SERIAL_LOG 0
#endif
#if KOTEL_SERIAL_LOG
#define KLog Serial
#else
struct KotelLogSink {
  template<typename T> size_t print(const T&) { return 0; }
  template<typename T> size_t print(const T&, int) { return 0; }
  size_t println() { return 0; }
  template<typename T> size_t println(const T&) { return 0; }
  template<typename T> size_t println(const T&, int) { return 0; }
  size_t printf(const char*, ...) { return 0; }
};
static KotelLogSink KLog;
#endif

// GitHub репозиторий для обновлений
#define GITHUB_REPO_OWNER "paha22russ"
#define GITHUB_REPO_NAME "esp"
#define GITHUB_VERSION_URL "https://raw.githubusercontent.com/" GITHUB_REPO_OWNER "/" GITHUB_REPO_NAME "/main/version.txt"
#define GITHUB_FIRMWARE_URL "https://raw.githubusercontent.com/" GITHUB_REPO_OWNER "/" GITHUB_REPO_NAME "/main/firmware.bin"
#define GITHUB_SPIFFS_URL "https://raw.githubusercontent.com/" GITHUB_REPO_OWNER "/" GITHUB_REPO_NAME "/main/spiffs.bin"

// Пины подключения
#define PIN_RELAY_FAN 16
#define PIN_RELAY_PUMP 17   // Контур 1 (дом)
#define PIN_RELAY_PUMP2 26  // Контур 2
#define PIN_RELAY_SENSORS 25  // Реле питания датчиков DS18B20
#define PIN_OLED_SDA 21
#define PIN_OLED_SCL 22
#define PIN_ENCODER_CLK 18
#define PIN_ENCODER_DT 19
#define PIN_ENCODER_SW 23
#define PIN_DS18B20_1 4  // OneWire шина 1: Подача, Обратка
#define PIN_DS18B20_2 5  // OneWire шина 2: Котельная, Улица
#define PIN_LED_BUILTIN 2  // Встроенный светодиод ESP32

// OLED дисплей (SSD1306 128x64, I2C)
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE);

// Переменные для энкодера
volatile bool encoderLocked = true;
portMUX_TYPE encoderMux = portMUX_INITIALIZER_UNLOCKED;
volatile int encoderQuarterSteps = 0;
volatile unsigned long encoderActivity = 0;
unsigned long encoderResetGeneration = 0;
volatile int encoderPosition = 0;
volatile int lastEncoderState = 0;
volatile int lastValidEncoderState = 0; // Последнее валидное состояние для фильтрации дребезга
int lastEncoderPosition = 0;
unsigned long lastEncoderChange = 0;
bool encoderButtonPressed = false;
unsigned long lastButtonPress = 0;
unsigned long lastEncoderRotation = 0; // Время последнего поворота энкодера
volatile unsigned long lastEncoderISRTime = 0; // Время последнего прерывания энкодера
volatile unsigned long lastEncoderISRCallTime = 0; // Время последнего вызова ISR (для защиты от дребезга)
volatile int encoderISRCount = 0; // Счетчик прерываний для отладки


WiFiManager wifiManager;
WebServer server(80);
class BrokerClient : public WiFiClient {
 public:
  using WiFiClient::connect;
  int connect(IPAddress ip, uint16_t port) override {
    return WiFiClient::connect(ip, port, 1500);
  }
} wifiClient;
PubSubClient mqttClient(wifiClient);
// lwIP synchronizes UTC in the background. The journal and OLED retain the configured offset.
struct BoilerClock {
  int32_t offsetSeconds = 0;
  bool isTimeSet() const { return time(nullptr) >= 1700000000; }
  uint32_t getEpochTime() const { return isTimeSet() ? uint32_t(time(nullptr) + offsetSeconds) : 0; }
  int getHours() const { return (getEpochTime() / 3600) % 24; }
  int getMinutes() const { return (getEpochTime() / 60) % 60; }
  void end() { esp_sntp_stop(); }
} timeClient;
WiFiUDP discoveryUDP;
bool discoveryUdpReady = false;
unsigned long lastDiscoveryBeacon = 0;

// OneWire и DallasTemperature для датчиков DS18B20 (две шины)
OneWire oneWire1(PIN_DS18B20_1);  // Шина 1: Подача, Обратка
DallasTemperature sensors1(&oneWire1);
OneWire oneWire2(PIN_DS18B20_2);  // Шина 2: Котельная, Улица
DallasTemperature sensors2(&oneWire2);

// Заглушки данных (заменить на реальные функции управления котлом)
SupplyGuard supplyGuard;
TemperatureFilter supplyFilter, returnFilter, boilerFilter, outsideFilter;
bool firstBusRequested = false, secondBusRequested = false;
bool firstBusReady = false, secondBusReady = false;
uint32_t lastConversionAt = 0;
bool requestFreshConversion = true;

// Reporting freshness is independent of the control and recovery timers.
bool supplyAvailable() {
  return supplyFilter.fresh(millis()) && supplyGuard.seen && !supplyGuard.fault &&
         uint32_t(millis() - supplyGuard.lastGood) <= SupplyGuard::sampleGapMs;
}
bool supplyFaultApplied = false;
bool supplyFaultFanWasOn = false;
unsigned long supplyFaultStart = 0;
bool otaSafeMode = false;
float supplyTemp = 0.0;
float returnTemp = 0.0;
float boilerTemp = 0.0;
float outdoorTemp = 0.0;
float homeTemp = 0.0;  // Температура в доме (получается с MQTT от ESP01)
unsigned long lastHomeTempUpdate = 0;  // Время последнего обновления температуры дома
const unsigned long HOME_TEMP_TIMEOUT = 300000;  // 5 минут - таймаут для определения offline датчика
bool homeTempSensorLWTOnline = false;  // LWT статус датчика температуры дома (true = online, false = offline)
float setpoint = 60.0;

// Структура для отслеживания истории температур (для определения тренда)
struct TemperatureHistory {
  float values[20];  // История последних 20 значений (увеличено)
  int index;         // Текущий индекс
  int count;         // Количество записанных значений
  unsigned long lastUpdate;  // Время последнего обновления
  bool isValid;      // Валидность данных (защита от помех)
};

TemperatureHistory supplyHistory = {{0}, 0, 0, 0, false};
TemperatureHistory returnHistory = {{0}, 0, 0, 0, false};
TemperatureHistory boilerHistory = {{0}, 0, 0, 0, false};
TemperatureHistory outdoorHistory = {{0}, 0, 0, 0, false};
TemperatureHistory homeHistory = {{0}, 0, 0, 0, false};

const float TEMP_CHANGE_THRESHOLD = 0.01;  // Минимальное изменение для определения тренда (°C)
const float TEMP_NOISE_THRESHOLD = 5.0;  // Максимальное изменение за один шаг (защита от помех)
const unsigned long TEMP_UPDATE_INTERVAL = 3000;  // Интервал обновления истории (3 сек для сбора 10 значений за 30 секунд)
const int TEMP_HISTORY_SIZE = 20;  // Размер истории (увеличено с 10 до 20 для более точного анализа)
const int TEMP_TREND_SAMPLES = 10;  // Количество значений для анализа тренда (увеличено с 5 до 10)

// Константы для защиты от застоя насоса
const unsigned long PUMP_ANTI_STAGNATION_INTERVAL = 30 * 60 * 1000;  // 30 минут в миллисекундах
const unsigned long PUMP_ANTI_STAGNATION_DURATION = 2 * 60 * 1000;   // 2 минуты в миллисекундах

// Выбег насоса после выключения системы (пока подача не стабилизируется)
bool pumpCoastActive = false;
unsigned long pumpCoastStartTime = 0;
unsigned long pumpStableSince = 0;
const unsigned long PUMP_COAST_MIN_MS = 2UL * 60UL * 1000UL;   // минимум 2 мин после выкл
const unsigned long PUMP_COAST_MAX_MS = 45UL * 60UL * 1000UL;  // максимум 45 мин
const unsigned long PUMP_STABLE_HOLD_MS = 3UL * 60UL * 1000UL; // стабильный тренд держать 3 мин
const float PUMP_RISE_GUARD_MIN_TEMP = 30.0;  // защита по росту подачи выше этой t°
const float PUMP_FROST_OUTDOOR_C = -5.0f;     // насосы при простое, если улица ниже этого
const unsigned long OUTDOOR_SENSOR_STALE_MS = 5UL * 60UL * 1000UL;
bool systemEnabledMqttPending = false;  // отложенная публикация (не из mqttCallback)
bool relaySettingsSavePending = false;  // EEPROM.commit нельзя из mqttCallback — откладываем
bool circuitsMqttPending = false;       // MQTT publish контуров — вне callback / после API
bool setpointMqttPending = false;       // публикация уставки после MQTT set — вне callback
const unsigned long CIRCUIT_TOGGLE_MIN_MS = 2500;   // анти-дребез API/MQTT по контурам
const unsigned long PUMP2_STAGGER_MS = 2000;        // второй насос через 2 с после первого
const unsigned long PUMP_BOOT_HOLD_BROWNOUT_MS = 10000;  // после просадки питания — пауза реле
unsigned long lastCircuitToggleMs = 0;
unsigned long pumpOutputsHoldUntilMs = 0;  // до этого момента не включаем насосы (после brownout)
bool pumpCircuitApplyPending = false;
bool pumpCircuitApplyDemand = false;
bool pumpCircuitApplyForceSafety = false;
bool pump2StaggerPending = false;
bool pump2StaggerTargetOn = false;
unsigned long pump2StaggerAtMs = 0;
// Переживает сторожевой сброс (не обрыв питания): где остановился прошлый цикл
RTC_DATA_ATTR char rtcLoopStage[16] = "boot";

void noteLoopStage(const char* stage) {
  if (!stage) return;
  strncpy(rtcLoopStage, stage, sizeof(rtcLoopStage) - 1);
  rtcLoopStage[sizeof(rtcLoopStage) - 1] = '\0';
}

// Константы для обнаружения прогорания угля
bool fanState = false;
bool pumpState = false;
bool pump2State = false;
bool systemEnabled = true;  // Флаг включения/выключения системы
String systemState = "IDLE";
int workMode = 0;  // 0 = Авто, 1 = Комфорт

// Контуры отопления: насос1 = дом, насос2 = второй контур
const char* stopReason = ""; // Assigned only static literals, reported with the MQTT snapshot.
bool circuit1Enabled = true;
bool circuit2Enabled = true;

// Защита от частых переключений вентилятора
unsigned long lastFanToggleTime = 0;  // Время последнего переключения вентилятора
const unsigned long FAN_TOGGLE_MIN_INTERVAL_MS = 10000;  // Минимальный интервал между переключениями (10 секунд)
float lastFanToggleTemp = 0;  // Температура при последнем переключении
const float FAN_TOGGLE_MIN_TEMP_DELTA = 0.3;  // Минимальное изменение температуры для переключения (0.3°C)

// Инженерное управление реле
bool manualFanControl = false;  // Ручное управление вентилятором
bool manualPumpControl = false;  // Ручное управление насосом 1
bool manualPump2Control = false;  // Ручное управление насосом 2
bool sensorsRelayState = true;  // Состояние реле датчиков (true = включено, false = выключено)
bool sensorsResetPending = false;  // Флаг ожидания автоматического включения реле датчиков
unsigned long sensorsResetStartTime = 0;  // Время начала ожидания сброса
const unsigned long SENSORS_RESET_DELAY = 3000;  // Задержка перед автоматическим включением (3 секунды)

// Переменные для асинхронного сканирования WiFi
bool wifiScanInProgress = false;
unsigned long wifiScanStartTime = 0;
int wifiScanResult = 0;
unsigned long lastManualControlTime = 0;  // Время последнего ручного управления
const unsigned long MANUAL_CONTROL_TIMEOUT = 2 * 60 * 1000;  // 2 минуты в миллисекундах

// Автоматический сброс питания датчиков при отсутствии обнаружения
unsigned long lastSensorsDetectedTime = 0;  // Время последнего успешного обнаружения датчиков
const unsigned long SENSORS_AUTO_RESET_TIMEOUT = 60 * 1000;  // 60 секунд в миллисекундах
bool sensorsAutoResetInProgress = false;  // Флаг активного автоматического сброса
unsigned long sensorsAutoResetStartTime = 0;  // Время начала автоматического сброса

// Отслеживание зависания датчиков (показания 0 или 85 градусов)
unsigned long lastValidSupplyTempTime = 0;  // Время последнего валидного показания подачи
unsigned long lastValidReturnTempTime = 0;  // Время последнего валидного показания обратки
unsigned long lastValidBoilerTempTime = 0;  // Время последнего валидного показания котельной
unsigned long lastValidOutdoorTempTime = 0;  // Время последнего валидного показания улицы
const unsigned long SENSORS_FREEZE_TIMEOUT = 60 * 1000;  // 60 секунд для зависания датчика

// Переменные для асинхронного чтения температур DS18B20
bool tempRequestPending = false;  // Флаг ожидания конвертации температуры
unsigned long tempRequestTime = 0;  // Время запроса температуры
const unsigned long TEMP_CONVERSION_DELAY = 800;  // Задержка для конвертации DS18B20 (мс)

// Переменные для подброса угля
bool coalFeedingActive = false;  // Флаг активного подброса угля
unsigned long coalFeedingStartTime = 0;  // Время начала подброса угля
const unsigned long COAL_FEEDING_DURATION = 10 * 60 * 1000;  // 10 минут в миллисекундах
bool fanStateBeforeCoalFeeding = false;  // Состояние вентилятора до подброса угля

// Переменная для отслеживания времени начала разогрева
HeatProgress heatProgress;
unsigned long heatingStartTime = 0;  // Время начала разогрева (для проверки таймаута)

// Переменные для защиты от застоя насоса
unsigned long lastPumpRunTime = 0;  // Время последнего запуска насоса

// Переменные для защиты от разгона без наддува
// Переменные для обнаружения прогорания угля
unsigned long coalBurnedCheckStart = 0;  // Время начала отслеживания падения температуры

// Переменные для обнаружения погасания котла
unsigned long fanStartTime = 0;  // Время начала работы вентилятора
float maxTempDuringFan = 0.0;   // Максимальная температура за время работы вентилятора
bool boilerExtinguished = false; // Флаг погасания котла
const float BOILER_EXTINGUISHED_TEMP_DROP = 5.0;  // Падение температуры на 5°C для определения погасания

// Переменные для контроля розжига
bool ignitionInProgress = false;  // Флаг активного розжига
unsigned long ignitionStartTime = 0;  // Время начала розжига
float ignitionStartTemp = 0.0;  // Температура при начале розжига
const float IGNITION_TEMP_INCREASE = 2.0;  // Минимальное повышение температуры для успешного розжига (°C)
const float IGNITION_PUMP_TEMP_C = 45.0f;     // насосы при розжиге холодного котла — только с этой температуры
const unsigned long IGNITION_PUMP2_DELAY_MS = 30000UL;
bool ignitionPumpHold = false;
bool ignitionPump1Released = false;
unsigned long ignitionPump2AtMs = 0;

constexpr int EVENT_LOG_MAX_ENTRIES = journal::capacity;
journal::Store eventStore;
bool eventLogSaveError = false;
EventLogEntry eventLog[EVENT_LOG_MAX_ENTRIES];
uint8_t eventLogWriteIndex = 0;  // Индекс для записи следующей записи
bool eventLogDirty = false;
unsigned long lastEventLogFlush = 0;

// Статистика работы
struct FanStatistics {
  unsigned long totalWorkTime = 0;  // Общее время работы вентилятора (миллисекунды)
  unsigned long dailyWorkTime = 0;  // Время работы за сегодня (миллисекунды)
  unsigned long lastDayReset = 0;   // Время последнего сброса дневной статистики
  int cycleCount = 0;               // Количество циклов включения/выключения
  int dailyCycleCount = 0;          // Количество циклов за сегодня
} fanStats;

// Флаг для отложенного сохранения в EEPROM
bool autoSettingsDirty = false;
unsigned long lastAutoSettingsChange = 0;
unsigned long lastAutoSettingsAttempt = 0;
bool autoSettingsSaveFailed = false;

// Глобальная переменная для отложенной перезагрузки
unsigned long pendingRebootTime = 0;

// Счетчик перезагрузок
uint32_t bootCount = 0;
String lastResetReason = "";

// Структура записи журнала перезагрузок
struct BootLogEntry {
  uint32_t bootCount;
  uint32_t timestamp;  // Unix timestamp
  char reason[20];      // Причина перезагрузки
  bool valid;           // Флаг валидности записи
};

BootLogEntry bootLog[BOOT_LOG_MAX_ENTRIES];
uint8_t bootLogWriteIndex = 0;  // Индекс для записи следующей записи

// Переменные для вычисления загрузки CPU
unsigned long loopStartTime = 0;
unsigned long totalLoopTime = 0;  // Суммарное время выполнения loop() за период (мкс)
unsigned long loopCount = 0;  // Количество выполнений loop() за период обновления
float cpuLoad = 0.0;  // Загрузка CPU в процентах (доля времени в loop vs период)
unsigned long maxLoopMs = 0;       // Текущий max за окно накопления
unsigned long maxLoopMsPub = 0;    // Последнее опубликованное значение для API
unsigned long lastCpuUpdate = 0;
const unsigned long CPU_UPDATE_INTERVAL = 1000;  // Обновление загрузки CPU раз в секунду

// Настройки MQTT (по умолчанию включен)
struct MqttSettings {
  bool enabled = true;  // По умолчанию включен
  String server = "m5.wqtt.ru";
  int port = 5374;
  bool useTLS = false;
  String user = "";
  String password = "";
  String prefix = "kotel/device1";
  int tempInterval = 10;
  int stateInterval = 30;
} mqttSettings;

// Настройки Авто (заглушки)
struct AutoSettings {
  float setpoint = 60.0;
  float minTemp = 45.0;
  float maxTemp = 75.0;
  float hysteresis = 2.0;
  float inertiaTemp = 55.0;
  int inertiaTime = 10;
  float overheatTemp = 77.0;
  int heatingTimeout = 120;
  int ignitionCold = 20;
  int ignitionWarm = 10;
  int extinguishMinutes = 60;
  int coalMinutes = 10;
} autoSettings;

// Настройки режима "Комфорт"
struct ComfortSettings {
  float targetHomeTemp = 24.0;  // Целевая температура в доме (°C)
  float minBoilerTemp = 45.0;  // Минимальная температура котла (°C)
  float maxBoilerTemp = 75.0;  // Максимальная температура котла (°C)
  float waitTemp = 65.0;  // Температура ожидания (°C)
  float catchUpTemp = 23.5;  // Догон до (°C) - начало снижения наддува
  int waitCoolingTime = 10;  // Время ожидания на промежуточной температуре (минуты)
  int waitAfterHeating1Time = 20;  // Время ожидания после первого разогрева (минуты)
  int waitAfterReductionTime = 25;  // Время ожидания после снижения наддува (минуты)
  int inertiaCheckInterval = 5;  // Интервал проверки инерции (минуты)
  float hysteresisOn = 0.5;  // Гистерезис включения (°C)
  float hysteresisOff = 0.3;  // Гистерезис выключения (°C)
  float hysteresisBoiler = 2.0;  // Гистерезис температуры котла (°C)
  float warningTemp = 85.0;  // Температура предупреждения (°C)
} comfortSettings;

// Переменные для режима "Комфорт"
String comfortState = "WAIT";  // Состояния: WAIT, HEATING_1, WAIT_COOLING, WAIT_HEATING, HEATING_2, COMFORT, MAINTAIN
unsigned long comfortStateStartTime = 0;  // Время входа в текущее состояние
float homeTempAtStateStart = 0.0;  // Температура дома при входе в состояние

// Настройки WiFi
struct WiFiSettings {
  String primarySSID = "";
  String primaryPassword = "";
  String backupSSID = "";
  String backupPassword = "";
  bool useBackup = false;  // Использовать резервный WiFi
  bool antennaTuning = false;  // Режим настройки антенны
} wifiSettings;
static bool wifiUsingBackup = false;
static uint32_t wifiAttemptStarted = 0;

// Настройки NTP
struct NTPSettings {
  bool enabled = true;
  String server = "ru.pool.ntp.org";  // Российский NTP сервер
  int timezone = 3;  // Часовой пояс (UTC+3 для Москвы)
  int updateInterval = 3600;  // Интервал обновления в секундах (1 час)
} ntpSettings;

// Настройки ML (Machine Learning) для обучения модели
struct MLSettings {
  bool enabled = true;  // По умолчанию включено
  int publishInterval = 10;  // Интервал публикации в секундах (по умолчанию 10 сек)
} mlSettings;

// Настройки реле (инженерные)
struct RelaySettings {
  bool fanOffIsLow = true;   // Выключено = LOW (true) или HIGH (false)
  bool pumpOffIsLow = true;  // Выключено = LOW (true) или HIGH (false)
  bool sensorsOffIsLow = true;  // Выключено = LOW (true) или HIGH (false) - обратная логика вентилятора
} relaySettings;

// Настройки обновлений через GitHub
struct UpdateSettings {
  bool autoCheckEnabled = false;  // Автоматическая проверка обновлений
  unsigned long checkInterval = 86400000;  // Интервал проверки в миллисекундах (24 часа)
  unsigned long lastCheckTime = 0;  // Время последней проверки
} updateSettings;

// Настройки туннеля через VPS (используются внешним агентом на ПК в локальной сети)
struct TunnelSettings {
  bool enabled = true;
  String vpsHost = "78.17.67.121";
  int vpsPort = 7000;
  String authToken = "";
  int remotePort = 18080;
  int localTargetPort = 80;
  String publicUrl = "http://78.17.67.121:18080";
  String tunnelName = "esp_kotel";
} tunnelSettings;

// Переменные для отслеживания прогресса обновления
struct UpdateProgress {
  bool isUpdating = false;  // Флаг активного обновления
  String stage = "";  // Этап обновления: "firmware", "spiffs"
  int percent = 0;  // Процент выполнения (0-100)
  String message = "";  // Сообщение о статусе
  unsigned long startTime = 0;  // Время начала обновления
  unsigned long bytesDownloaded = 0;  // Загружено байт
  unsigned long totalBytes = 0;  // Всего байт
  float speedKBps = 0.0;  // Скорость загрузки в KB/s
} updateProgress;

// Результат последнего OTA (NVS — переживает прошивку и SPIFFS)
enum OtaResultStatus : uint8_t {
  OTA_RES_NONE = 0,
  OTA_RES_SUCCESS = 1,
  OTA_RES_FAIL = 2,
  OTA_RES_PENDING = 3
};

struct OtaResultState {
  uint8_t status = OTA_RES_NONE;
  char fromVersion[16] = {0};
  char toVersion[16] = {0};
  char message[96] = {0};
  uint32_t bootCountAtSave = 0;
} otaResult;

Preferences otaPrefs;
const unsigned long OTA_SUCCESS_AUTO_CLEAR_MS = 45UL * 60UL * 1000UL;  // успех висит ~45 мин после загрузки

// Структура для привязки датчиков
struct SensorMapping {
  String supply = "";
  String return_sensor = "";
  String boiler = "";
  String outside = "";
} sensorMapping;

// Forward declarations
void startCoalFeeding();
void stopCoalFeeding();
void checkCoalFeeding();
int getCoalFeedingRemainingSeconds();
void updateDisplay();
void setupOTA();
void serviceSupplyGuard(unsigned long now);
void forceOtaOutputs();
void beginOtaSafeMode();
void endOtaSafeMode();
void updateTemperatures();
void sensorPowerChanged();
float getTemperatureByAddress(String address);
void saveWiFiSettingsToEEPROM();
void loadWiFiSettingsFromEEPROM();
void saveUpdateSettingsToEEPROM();
void loadUpdateSettingsFromEEPROM();
String buildFrpcConfig();
bool connectToWiFi();
void saveMLSettingsToEEPROM();
void loadMLSettingsFromEEPROM();
void publishMqttML();
void syncRelays();  // Синхронизация состояния реле с переменными
void beginFanCycle(unsigned long now);
void endFanCycle();
void setFanDesired(bool on);
void setPumpDesired(bool on);
void setPump2Desired(bool on);
void writeActuatorGpios();
bool isSupplyTempValid();
void saveRelaySettingsToEEPROM();
void loadRelaySettingsFromEEPROM();
void saveComfortSettingsToEEPROM();
void loadComfortSettingsFromEEPROM();
void saveWorkModeToEEPROM();
void loadWorkModeFromEEPROM();
void logEvent(const char* eventType, const char* details);
void saveEventLogToSpiffs();
void loadEventLogFromSpiffs();
void handleEventsGet();
void handleEventsTxt();
void handleEventsClear();
void saveFanStatsToEEPROM();
void loadFanStatsFromEEPROM();
void startIgnition();
void armIgnitionPumpHold();
void clearIgnitionPumpHold();
void serviceIgnitionPumps(unsigned long now);

void checkBoilerExtinguished(unsigned long now);
void checkIgnitionProgress(unsigned long now);
bool isFaultStopState();
bool clearSoftStopFaults(const char* source);
void applySystemEnable(bool enable, const char* source);
void startPumpCoast(const char* reason);
void updatePumpLogic(unsigned long now);
void applyPumpCircuitOutputs(bool demand, bool forceSafety);
void queuePumpCircuitApply(bool demand, bool forceSafety);
void processPumpStagger(unsigned long now);
void drivePumpPin(uint8_t pin, int level);
void bootEnergizePumps();
bool outdoorForcesPumps();
void applyBootCircuitsFromSettings();
void servicePumpBootWindow();
void publishSystemEnabledMqtt();
void queueSystemEnabledMqtt();
bool parseMqttOnOff(const String& message, bool& enableOut);
void handleCircuits();
void saveOtaResult(uint8_t status, const char* fromVer, const char* toVer, const char* message);
void loadOtaResult();
void reconcileOtaResult(const char* remoteVersion = nullptr);
void clearOtaResult();
void handleUpdateAck();
void handleTunnelSettingsGet();
void handleTunnelSettingsPost();
void handleTunnelFrpcConfig();


// Насос ВКЛ = HIGH. GPIO26 (насос 2) удерживается RTC-защёлкой и не отпускает реле на WDT.
void drivePumpPin(uint8_t pin, int level) {
  if (pin == PIN_RELAY_PUMP2) {
    gpio_hold_dis((gpio_num_t)PIN_RELAY_PUMP2);
  }
  pinMode(pin, OUTPUT);
  digitalWrite(pin, level);
  if (pin == PIN_RELAY_PUMP2 && level == HIGH) {
    gpio_set_level((gpio_num_t)PIN_RELAY_PUMP2, 1);
    gpio_hold_en((gpio_num_t)PIN_RELAY_PUMP2);
    gpio_deep_sleep_hold_en();
  }
}

// Сразу после сброса, до Wi-Fi: насос 1 сразу, насос 2 через 2 с (просадка питания).
void bootEnergizePumps() {
  pinMode(PIN_RELAY_FAN, OUTPUT);
  pinMode(PIN_RELAY_PUMP, OUTPUT);
  pinMode(PIN_RELAY_PUMP2, OUTPUT);
  pinMode(PIN_RELAY_SENSORS, OUTPUT);
  digitalWrite(PIN_RELAY_FAN, LOW);
  pumpState = true;
  pump2State = false;
  pump2StaggerPending = true;
  pump2StaggerTargetOn = true;
  pump2StaggerAtMs = millis() + PUMP2_STAGGER_MS;
  drivePumpPin(PIN_RELAY_PUMP, HIGH);
  drivePumpPin(PIN_RELAY_PUMP2, LOW);
  sensorsRelayState = true;
  digitalWrite(PIN_RELAY_SENSORS, HIGH);
  sensorPowerChanged();
  noteLoopStage("pumps");
}

// После чтения EEPROM: выключенный контур гасим, разрешённый держим включённым.
void applyBootCircuitsFromSettings() {
  if (outdoorForcesPumps()) return; // Keep boot circulation until the first outdoor sample.
  if (!circuit1Enabled) {
    pumpState = false;
    drivePumpPin(PIN_RELAY_PUMP, relaySettings.pumpOffIsLow ? LOW : HIGH);
  } else if (!pumpState) {
    pumpState = true;
    drivePumpPin(PIN_RELAY_PUMP, HIGH);
  }
  if (!circuit2Enabled) {
    pump2StaggerPending = false;
    pump2State = false;
    drivePumpPin(PIN_RELAY_PUMP2, relaySettings.pumpOffIsLow ? LOW : HIGH);
  } else if (!pump2State && !pump2StaggerPending) {
    pump2StaggerPending = true;
    pump2StaggerTargetOn = true;
    pump2StaggerAtMs = millis() + PUMP2_STAGGER_MS;
  }
}

void servicePumpBootWindow() {
  esp_task_wdt_reset();
  processPumpStagger(millis());
}

// Функция обработки прерывания энкодера с улучшенной фильтрацией дребезга
void IRAM_ATTR encoderISR() {
  portENTER_CRITICAL_ISR(&encoderMux);
  int current = (digitalRead(PIN_ENCODER_CLK) << 1) | digitalRead(PIN_ENCODER_DT);
  int previous = lastEncoderState;
  lastEncoderState = current;
  if (current != previous) encoderActivity = millis();
  if (encoderLocked || ((previous ^ current) == 3)) {
    encoderQuarterSteps = 0;
  } else if (previous != current) {
    int direction = ((previous == 0 && current == 1) ||
                     (previous == 1 && current == 3) ||
                     (previous == 3 && current == 2) ||
                     (previous == 2 && current == 0)) ? -1 : 1;
    encoderQuarterSteps += direction;
    // Four consecutive net edges form a detent even with a 00 resting state.
    if (encoderQuarterSteps == 4 || encoderQuarterSteps == -4) {
      if (encoderQuarterSteps == 4 && encoderPosition < 16) ++encoderPosition;
      if (encoderQuarterSteps == -4 && encoderPosition > -16) --encoderPosition;
      encoderQuarterSteps = 0;
    }
  }
  portEXIT_CRITICAL_ISR(&encoderMux);
}

// Обновление дисплея OLED
void updateDisplay() {
  const uint32_t now = millis();
  const bool fresh = supplyAvailable();
  const bool hot = systemState == "OVERHEAT" || comfortState == "OVERHEAT" ||
    (fresh && supplyTemp >= (workMode == 1 ? comfortSettings.warningTemp : autoSettings.overheatTemp));
  const char* mode = hot ? "ПЕРЕГРЕВ" :
    supplyGuard.fault ? "АВАРИЯ ДАТЧИКА" :
    systemState == "ОШИБКА_РОЗЖИГА" ? "ОШИБКА РОЗЖИГА" :
    systemState == "HEATING_TIMEOUT" ? "ДОЛГИЙ НАГРЕВ" :
    systemState == "COAL_BURNED" ? "УГОЛЬ ПРОГОРЕЛ" :
    !sensorsRelayState ? "СБРОС ДАТЧИКОВ" :
    (!fresh || supplyFilter.recheck) ? "ЖДУ ДАТЧИК" :
    coalFeedingActive ? "ПОДБРОС" :
    ignitionInProgress ? "РОЗЖИГ" :
    boilerExtinguished || systemState == "КОТЕЛ_ПОГАС" ? "КОТЕЛ ПОГАС" :
    systemState == "HIGH_TEMP" ? "ВЫСОКАЯ ТЕМП." :
    !systemEnabled ? "ВЫКЛЮЧЕН" : fanState ? "НАГРЕВ" :
    workMode == 1 ? "КОМФОРТ" : "ОЖИДАНИЕ";
  u8g2.clearBuffer();
  const auto small = u8g2_font_5x8_t_cyrillic;
  u8g2.setFont(small);
  u8g2.drawUTF8(2, 8, "ПОДАЧА");
  u8g2.drawUTF8(78, 8, "УСТАВКА");
  u8g2.drawVLine(71, 0, 32);
  if (encoderLocked) {
    u8g2.drawFrame(118, 4, 8, 6);
    u8g2.drawFrame(120, 1, 4, 4);
  }
  char value[16] = "--";
  if (!hot && !supplyGuard.fault && supplyFilter.held(now))
    snprintf(value, sizeof(value), "~%.1f", supplyFilter.displayed);
  else if (fresh) snprintf(value, sizeof(value), "%.1f", supplyTemp);
  u8g2.setFont(u8g2_font_ncenB14_tr);
  u8g2.drawStr(1, 30, value);
  u8g2.drawCircle(4 + u8g2.getStrWidth(value), 16, 2);
  snprintf(value, sizeof(value), "%.1f", setpoint);
  u8g2.setFont(u8g2_font_ncenB10_tr);
  u8g2.drawStr(78, 28, value);
  u8g2.drawCircle(81 + u8g2.getStrWidth(value), 18, 2);
  u8g2.drawHLine(0, 34, 128);
  u8g2.setFont(small);
  // Two rotor positions, advanced only while the actual fan output is on.
  u8g2.drawCircle(7, 42, 5);
  if (fanState && (now / 350) % 2) {
    u8g2.drawLine(4,39,10,45); u8g2.drawLine(4,45,10,39);
  } else if (fanState) {
    u8g2.drawHLine(3,42,9); u8g2.drawVLine(7,38,9);
  }
  u8g2.drawUTF8(16, 45, fanState ? "ВЕНТ ВКЛ" : "ВЕНТ ВЫКЛ");
  for (int i = 0; i < 2; ++i) {
    int x = 76 + 28 * i;
    if (i ? pump2State : pumpState) u8g2.drawDisc(x,42,4);
    else u8g2.drawCircle(x,42,4);
    u8g2.drawUTF8(x+7,45,i ? "Н2" : "Н1");
  }
  char clock[18] = "--:--";
  if (coalFeedingActive || ignitionInProgress) {
    unsigned long sec = coalFeedingActive ? getCoalFeedingRemainingSeconds() :
      uint32_t(now - ignitionStartTime) / 1000;
    snprintf(clock, sizeof(clock), "%02lu:%02lu", sec / 60, sec % 60);
  } else if (ntpSettings.enabled && timeClient.isTimeSet()) {
    snprintf(clock, sizeof(clock), "%02d:%02d", timeClient.getHours(), timeClient.getMinutes());
  }
  u8g2.drawBox(0, 50, 128, 14);
  u8g2.setDrawColor(0);
  u8g2.drawUTF8(3, 60, mode);
  u8g2.drawStr(125 - u8g2.getStrWidth(clock),60,clock);
  u8g2.setDrawColor(1);
  u8g2.sendBuffer();
}


// Функция получения температуры по адресу датчика (проверяет обе шины)
float getTemperatureByAddress(String address) {
  if (address.length() != 16) {
    return DEVICE_DISCONNECTED_C;
  }
  
  DeviceAddress deviceAddress;
  // Преобразуем строку адреса в массив байт
  for (uint8_t i = 0; i < 8; i++) {
    String byteStr = address.substring(i * 2, i * 2 + 2);
    deviceAddress[i] = strtol(byteStr.c_str(), NULL, 16);
  }
  
  // Проверяем первую шину
  if (firstBusRequested && sensors1.validAddress(deviceAddress)) {
    float temp = sensors1.getTempC(deviceAddress);
    if (temp != DEVICE_DISCONNECTED_C && temp != -127.0) {
      return temp;
    }
  }
  
  // Проверяем вторую шину
  if (secondBusRequested && sensors2.validAddress(deviceAddress)) {
    float temp = sensors2.getTempC(deviceAddress);
    if (temp != DEVICE_DISCONNECTED_C && temp != -127.0) {
      return temp;
    }
  }
  
  return DEVICE_DISCONNECTED_C;
}

// Функция добавления значения в историю с защитой от помех
void addToHistory(TemperatureHistory* history, float newValue) {
  unsigned long now = millis();
  
  // Проверка на валидность значения
  if (newValue < -50.0 || newValue > 150.0) {
    // Недопустимое значение - помеха
    history->isValid = false;
    return;
  }
  
  // Защита от резких скачков (помехи)
  if (history->count > 0) {
    float lastValue = history->values[(history->index - 1 + TEMP_HISTORY_SIZE) % TEMP_HISTORY_SIZE];
    float diff = abs(newValue - lastValue);
    
    if (diff > TEMP_NOISE_THRESHOLD) {
      // Слишком большой скачок - вероятно помеха
      // Для датчика обратки делаем более мягкую проверку (он часто отваливается)
      if (history != &returnHistory || diff > TEMP_NOISE_THRESHOLD * 2) {
        history->isValid = false;
        return;
      }
    }
  }
  
  // Добавляем значение в историю
  history->values[history->index] = newValue;
  history->index = (history->index + 1) % TEMP_HISTORY_SIZE;
  if (history->count < TEMP_HISTORY_SIZE) {
    history->count++;
  }
  history->lastUpdate = now;
  history->isValid = true;
}

// Функция определения тренда температуры
// Возвращает: 1 = рост, 0 = стабильно, -1 = падение
int getTemperatureTrend(TemperatureHistory* history) {
  if (history->count < TEMP_TREND_SAMPLES || !history->isValid) {
    return 0; // Недостаточно данных или невалидные данные
  }
  
  // Берем последние TEMP_TREND_SAMPLES значений для анализа
  int samples = min(TEMP_TREND_SAMPLES, history->count);
  float firstHalf = 0, secondHalf = 0;
  
  // Первая половина (старые значения) - первые samples/2 значений
  int firstCount = samples / 2;
  for (int i = 0; i < firstCount; i++) {
    int idx = (history->index - samples + i + TEMP_HISTORY_SIZE) % TEMP_HISTORY_SIZE;
    firstHalf += history->values[idx];
  }
  firstHalf /= firstCount;
  
  // Вторая половина (новые значения) - последние samples/2 значений
  int secondCount = samples - firstCount;
  for (int i = firstCount; i < samples; i++) {
    int idx = (history->index - samples + i + TEMP_HISTORY_SIZE) % TEMP_HISTORY_SIZE;
    secondHalf += history->values[idx];
  }
  secondHalf /= secondCount;
  
  float diff = secondHalf - firstHalf;
  
  if (diff > TEMP_CHANGE_THRESHOLD) {
    return 1; // Рост
  } else if (diff < -TEMP_CHANGE_THRESHOLD) {
    return -1; // Падение
  }
  
  return 0; // Стабильно
}

// Cancelling a conversion never extends the safety watchdog.
void sensorPowerChanged() {
  tempRequestPending = false;
  requestFreshConversion = true;
  firstBusReady = secondBusReady = false;
  supplyFilter.powerChanged();
  returnFilter.powerChanged();
  boilerFilter.powerChanged();
  outsideFilter.powerChanged();
  if (supplyGuard.seen) logEvent("SENSOR_POWER", sensorsRelayState ? "Питание датчиков вкл" : "Питание датчиков выкл");
  supplyGuard.sample(millis(), DEVICE_DISCONNECTED_C, false);
}

void updateTemperatures() {
  if (!sensorsRelayState) return;
  if (!tempRequestPending) {
    // Device counts can be stale after a power cycle. Broadcast on both buses.
    requestFreshConversion = false;
    firstBusRequested = oneWire1.reset() != 0;
    secondBusRequested = oneWire2.reset() != 0;
    if (firstBusRequested) sensors1.requestTemperatures();
    if (secondBusRequested) sensors2.requestTemperatures();
    tempRequestTime = millis();
    tempRequestPending = true;
    return;
  }
  uint32_t now = millis();
  if (uint32_t(now - tempRequestTime) < TEMP_CONVERSION_DELAY) return;
  tempRequestPending = false;
  // Check both buses before the first scratchpad read resets either bus.
  if (firstBusRequested && !sensors1.isParasitePowerMode())
    firstBusRequested = sensors1.isConversionComplete();
  if (secondBusRequested && !sensors2.isParasitePowerMode())
    secondBusRequested = sensors2.isConversionComplete();

  firstBusReady = firstBusRequested;
  secondBusReady = secondBusRequested;
  lastConversionAt = now;
  auto readChannel = [&](const String& address, TemperatureFilter& filter,
                         float& target, unsigned long& stamp, TemperatureHistory& history) {
    float raw = getTemperatureByAddress(address);
    const bool supply = &filter == &supplyFilter;
    const float limit = workMode == 1 ? comfortSettings.warningTemp : autoSettings.overheatTemp;
    const bool restarting = filter.recovering;
    if (!filter.accept(now, raw, supply ? limit : 126.0f)) {
      if (filter.pending85) {
        requestFreshConversion = true;
        if (supply && raw >= limit) setFanDesired(false);
      }
      return false;
    }
    if (filter.recheck) requestFreshConversion = true;
    if (supply && raw >= limit) {
      setFanDesired(false);
      if (restarting) {
        char detail[50];
        snprintf(detail, sizeof(detail), "Первая подача %.2f C", raw);
        logEvent("SENSOR_HOT", detail);
        requestFreshConversion = true;
      }
    }
    // A previous power-on value must not permanently pin the return temperature.
    // Trend filtering is independent of the actual reading.
    target = raw;
    stamp = now;
    addToHistory(&history, raw);
    return true;
  };
  bool ok = readChannel(sensorMapping.supply, supplyFilter, supplyTemp,
                        lastValidSupplyTempTime, supplyHistory);
  supplyGuard.sample(now, supplyTemp, ok);
  readChannel(sensorMapping.return_sensor, returnFilter, returnTemp,
              lastValidReturnTempTime, returnHistory);
  readChannel(sensorMapping.boiler, boilerFilter, boilerTemp,
              lastValidBoilerTempTime, boilerHistory);
  readChannel(sensorMapping.outside, outsideFilter, outdoorTemp,
              lastValidOutdoorTempTime, outdoorHistory);
}

// Проверка зависания датчиков (0 или 85 градусов) и автоматический сброс питания
void checkSensorsFreeze() {
  unsigned long now = millis();
  
  // Не запускаем второй сброс во время ручного отключения.
  if (!sensorsRelayState || sensorsAutoResetInProgress) {
    return;
  }
  
  // Проверяем каждый датчик на зависание
  bool needReset = false;
  String frozenSensor = "";
  
  // Проверка датчика подачи
  if (sensorMapping.supply.length() == 16 && lastValidSupplyTempTime > 0) {
    unsigned long timeSinceValid = (now >= lastValidSupplyTempTime) ? (now - lastValidSupplyTempTime) : (ULONG_MAX - lastValidSupplyTempTime + now);
    if (timeSinceValid >= SENSORS_FREEZE_TIMEOUT) {
      needReset = true;
      frozenSensor = "supply";
      KLog.print("[Зависание датчиков] Датчик подачи завис (0 или 85°C) более 60 секунд, выполняю сброс питания...");
    }
  }
  
  // Проверка датчика обратки
  if (sensorMapping.return_sensor.length() == 16 && lastValidReturnTempTime > 0) {
    unsigned long timeSinceValid = (now >= lastValidReturnTempTime) ? (now - lastValidReturnTempTime) : (ULONG_MAX - lastValidReturnTempTime + now);
    if (timeSinceValid >= SENSORS_FREEZE_TIMEOUT) {
      needReset = true;
      frozenSensor = "return";
      KLog.print("[Зависание датчиков] Датчик обратки завис (0 или 85°C) более 60 секунд, выполняю сброс питания...");
    }
  }
  
  // Проверка датчика котельной
  if (sensorMapping.boiler.length() == 16 && lastValidBoilerTempTime > 0) {
    unsigned long timeSinceValid = (now >= lastValidBoilerTempTime) ? (now - lastValidBoilerTempTime) : (ULONG_MAX - lastValidBoilerTempTime + now);
    if (timeSinceValid >= SENSORS_FREEZE_TIMEOUT) {
      needReset = true;
      frozenSensor = "boiler";
      KLog.print("[Зависание датчиков] Датчик котельной завис (0 или 85°C) более 60 секунд, выполняю сброс питания...");
    }
  }
  
  // Проверка датчика улицы (только 85°C, так как 0°C - валидное значение зимой)
  if (sensorMapping.outside.length() == 16 && lastValidOutdoorTempTime > 0) {
    // Проверяем, что текущее показание действительно 85°C (зависание)
    if (outdoorTemp >= 84.9) {
      unsigned long timeSinceValid = (now >= lastValidOutdoorTempTime) ? (now - lastValidOutdoorTempTime) : (ULONG_MAX - lastValidOutdoorTempTime + now);
      if (timeSinceValid >= SENSORS_FREEZE_TIMEOUT) {
        needReset = true;
        frozenSensor = "outside";
        KLog.print("[Зависание датчиков] Датчик улицы завис (85°C) более 60 секунд, выполняю сброс питания...");
      }
    }
  }
  
  // Если нужно сбросить питание
  if (needReset) {
    KLog.println(frozenSensor);
    sensorsRelayState = false;
    int sensorsLevel = relaySettings.sensorsOffIsLow ? LOW : HIGH;
    digitalWrite(PIN_RELAY_SENSORS, sensorsLevel);
    sensorPowerChanged();
    sensorsAutoResetInProgress = true;
    sensorsAutoResetStartTime = now;
    // Сбрасываем таймеры валидных показаний
    lastValidSupplyTempTime = 0;
    lastValidReturnTempTime = 0;
    lastValidBoilerTempTime = 0;
    lastValidOutdoorTempTime = 0;
  }
}

// Проверка обнаружения датчиков и автоматический сброс при отсутствии
void checkSensorsDetection() {
  unsigned long now = millis();
  
  // Если идет автоматический сброс, обрабатываем его
  if (sensorsAutoResetInProgress) {
    unsigned long elapsed = (now >= sensorsAutoResetStartTime) ? (now - sensorsAutoResetStartTime) : (ULONG_MAX - sensorsAutoResetStartTime + now);
    
    if (elapsed >= SENSORS_RESET_DELAY) {
      // Время сброса прошло, включаем реле обратно
      sensorsRelayState = true;
      digitalWrite(PIN_RELAY_SENSORS, HIGH);
      sensorPowerChanged();
      sensorsAutoResetInProgress = false;
      lastSensorsDetectedTime = now;  // Сбрасываем таймер после сброса
      KLog.println("[Авто-сброс датчиков] Реле включено после автоматического сброса");
    }
    return;  // Во время сброса не проверяем обнаружение
  }
  
  if (!sensorsRelayState) return;
  // Проверяем обнаружение датчиков (периодически, не каждый цикл)
  static unsigned long lastDetectionCheck = 0;
  // Полный поиск OneWire глушит прерывания и рядом с Wi-Fi роняет сторожевой таймер.
  // Пока датчики есть — используем уже известное число. Поиск только если шина пустая.
  if (now - lastDetectionCheck > 60000UL || now < lastDetectionCheck) {
    lastDetectionCheck = now;
    int count1 = sensors1.getDeviceCount();
    int count2 = sensors2.getDeviceCount();
    if (count1 + count2 == 0) {
      noteLoopStage("scan");
      esp_task_wdt_reset();
      tempRequestPending = false;
      requestFreshConversion = true;
      sensors1.begin();
      sensors2.begin();
      sensors1.setWaitForConversion(false);
      sensors2.setWaitForConversion(false);
      esp_task_wdt_reset();
      count1 = sensors1.getDeviceCount();
      count2 = sensors2.getDeviceCount();
      noteLoopStage("temp");
    }
    int totalCount = count1 + count2;
    
    if (totalCount > 0) {
      // Датчики обнаружены - обновляем время последнего обнаружения
      if (lastSensorsDetectedTime == 0 || (now - lastSensorsDetectedTime > 1000 || now < lastSensorsDetectedTime)) {
        lastSensorsDetectedTime = now;
      }
    } else {
      // Датчики не обнаружены - проверяем таймаут
      if (lastSensorsDetectedTime > 0) {
        unsigned long timeSinceDetection = (now >= lastSensorsDetectedTime) ? (now - lastSensorsDetectedTime) : (ULONG_MAX - lastSensorsDetectedTime + now);
        
        if (timeSinceDetection >= SENSORS_AUTO_RESET_TIMEOUT) {
          // Прошло 60 секунд без обнаружения - выполняем автоматический сброс
          KLog.println("[Авто-сброс датчиков] Датчики не обнаружены 60 секунд, выполняю сброс питания...");
          sensorsRelayState = false;
          int sensorsLevel = relaySettings.sensorsOffIsLow ? LOW : HIGH;
          digitalWrite(PIN_RELAY_SENSORS, sensorsLevel);
          sensorPowerChanged();
          sensorsAutoResetInProgress = true;
          sensorsAutoResetStartTime = now;
        }
      } else {
        // Если lastSensorsDetectedTime == 0, значит это первая проверка - устанавливаем время
        lastSensorsDetectedTime = now;
      }
    }
  }
}

// Функции работы с EEPROM
bool saveAutoSettingsToEEPROM() {
  lastAutoSettingsAttempt = millis();
  autoSettingsDirty = true;
  
  // Сохранение через JSON для надежности
  String json;
  DynamicJsonDocument doc(2048);
  doc["setpoint"] = autoSettings.setpoint;
  doc["minTemp"] = autoSettings.minTemp;
  doc["maxTemp"] = autoSettings.maxTemp;
  doc["hysteresis"] = autoSettings.hysteresis;
  doc["inertiaTemp"] = autoSettings.inertiaTemp;
  doc["inertiaTime"] = autoSettings.inertiaTime;
  doc["overheatTemp"] = autoSettings.overheatTemp;
  doc["heatingTimeout"] = autoSettings.heatingTimeout;
  doc["ignitionCold"] = autoSettings.ignitionCold;
  doc["ignitionWarm"] = autoSettings.ignitionWarm;
  doc["extinguishMinutes"] = autoSettings.extinguishMinutes;
  doc["coalMinutes"] = autoSettings.coalMinutes;
  serializeJson(doc, json);
  
  if (doc.overflowed() || (!writeSettingsJson("auto", json) || readSettingsJson("auto") != json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
    if (!autoSettingsSaveFailed) {
      char details[80];
      snprintf(details, sizeof(details), "auto save: %s; retry", settingsStoreLastError);
      logEvent("SETTINGS_ERROR", details);
    }
    autoSettingsSaveFailed = true;
    return false;
  }
  autoSettingsDirty = false;
  if (autoSettingsSaveFailed) logEvent("SETTINGS_OK", "auto save recovered");
  autoSettingsSaveFailed = false;
  return true;
}

void serviceAutoSettingsSave() {
  const unsigned long current = millis();
  if (autoSettingsDirty &&
      static_cast<unsigned long>(current - lastAutoSettingsChange) >= 2000UL &&
      (!autoSettingsSaveFailed ||
       static_cast<unsigned long>(current - lastAutoSettingsAttempt) >= 5000UL)) {
    saveAutoSettingsToEEPROM();
  }
}

void loadAutoSettingsFromEEPROM() {
  String json = readSettingsJson("auto");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      DeserializationError error = deserializeJson(doc, json);
      
      if (error == DeserializationError::Ok) {
        // Загрузка значений с проверкой валидности
        if (doc.containsKey("setpoint")) {
          float val = doc["setpoint"];
          if (val >= 40 && val <= 80) autoSettings.setpoint = val;
        }
        if (doc.containsKey("minTemp")) {
          float val = doc["minTemp"];
          if (val >= 30 && val <= 60) autoSettings.minTemp = val;
        }
        if (doc.containsKey("maxTemp")) {
          float val = doc["maxTemp"];
          if (val >= 60 && val <= 90) autoSettings.maxTemp = val;
        }
        if (doc.containsKey("hysteresis")) {
          float val = doc["hysteresis"];
          if (val >= 0.5 && val <= 10) autoSettings.hysteresis = val;
        }
        if (doc.containsKey("inertiaTemp")) {
          float val = doc["inertiaTemp"];
          if (val >= 40 && val <= 70) autoSettings.inertiaTemp = val;
        }
        if (doc.containsKey("inertiaTime")) {
          int val = doc["inertiaTime"];
          if (val >= 1 && val <= 60) autoSettings.inertiaTime = val;
        }
        if (doc.containsKey("overheatTemp")) {
          float val = doc["overheatTemp"];
          if (val >= 70 && val <= 90) autoSettings.overheatTemp = val;
        }
        // A legacy 30-minute factory value becomes 120 once. New records include ignitionCold.
        if (!doc.containsKey("ignitionCold") && doc["heatingTimeout"] == 30) {
          doc["heatingTimeout"] = 120;
        }
        if (doc["heatingTimeout"].is<int>()) {
          int value = doc["heatingTimeout"];
          if (value >= 10 && value <= 120) autoSettings.heatingTimeout = value;
        }
        if (doc["ignitionCold"].is<int>()) {
          int value = doc["ignitionCold"];
          if (value >= 1 && value <= 20) autoSettings.ignitionCold = value;
        }
        if (doc["ignitionWarm"].is<int>()) {
          int value = doc["ignitionWarm"];
          if (value >= 1 && value <= 10) autoSettings.ignitionWarm = value;
        }
        if (doc["extinguishMinutes"].is<int>()) {
          int value = doc["extinguishMinutes"];
          if (value >= 10 && value <= 60) autoSettings.extinguishMinutes = value;
        }
        if (doc["coalMinutes"].is<int>()) {
          int value = doc["coalMinutes"];
          if (value >= 1 && value <= 10) autoSettings.coalMinutes = value;
        }
        setpoint = autoSettings.setpoint;
      } else {
        saveAutoSettingsToEEPROM();
      }
    } else {
      saveAutoSettingsToEEPROM();
    }
  } else {
    KLog.println("EEPROM empty, using defaults");
    saveAutoSettingsToEEPROM();
  }
}

void saveMqttSettingsToEEPROM() {
  String json;
  DynamicJsonDocument doc(2048);
  doc["enabled"] = mqttSettings.enabled;
  doc["server"] = mqttSettings.server;
  doc["port"] = mqttSettings.port;
  doc["useTLS"] = mqttSettings.useTLS;
  doc["user"] = mqttSettings.user;
  doc["password"] = mqttSettings.password;
  doc["prefix"] = mqttSettings.prefix;
  doc["tempInterval"] = mqttSettings.tempInterval;
  doc["stateInterval"] = mqttSettings.stateInterval;
  serializeJson(doc, json);
  
  if (doc.overflowed() || !writeSettingsJson("mqtt", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
}

void loadMqttSettingsFromEEPROM() {
  String json = readSettingsJson("mqtt");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      deserializeJson(doc, json);
      if (doc.containsKey("enabled")) mqttSettings.enabled = doc["enabled"];
      if (doc.containsKey("server")) mqttSettings.server = doc["server"].as<String>();
      if (doc.containsKey("port")) mqttSettings.port = doc["port"];
      if (doc.containsKey("useTLS")) mqttSettings.useTLS = doc["useTLS"];
      if (doc.containsKey("user")) mqttSettings.user = doc["user"].as<String>();
      if (doc.containsKey("password")) mqttSettings.password = doc["password"].as<String>();
      if (doc.containsKey("prefix")) mqttSettings.prefix = doc["prefix"].as<String>();
      if (doc.containsKey("tempInterval")) mqttSettings.tempInterval = doc["tempInterval"];
      if (doc.containsKey("stateInterval")) mqttSettings.stateInterval = doc["stateInterval"];
    }
  }
}

void saveSensorMappingToEEPROM() {
  String json;
  DynamicJsonDocument doc(2048);
  doc["supply"] = sensorMapping.supply;
  doc["return"] = sensorMapping.return_sensor;
  doc["boiler"] = sensorMapping.boiler;
  doc["outside"] = sensorMapping.outside;
  serializeJson(doc, json);
  
  if (doc.overflowed() || !writeSettingsJson("sensors", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
  KLog.println("Sensor mapping saved to EEPROM");
}

void loadSensorMappingFromEEPROM() {
  String json = readSettingsJson("sensors");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      deserializeJson(doc, json);
      if (doc.containsKey("supply")) sensorMapping.supply = doc["supply"].as<String>();
      if (doc.containsKey("return")) sensorMapping.return_sensor = doc["return"].as<String>();
      if (doc.containsKey("boiler")) sensorMapping.boiler = doc["boiler"].as<String>();
      if (doc.containsKey("outside")) sensorMapping.outside = doc["outside"].as<String>();
      KLog.println("Sensor mapping loaded from EEPROM");
    }
  }
}

void saveSystemEnabledToEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.put(EEPROM_ADDR_SYSTEM, systemEnabled);
  EEPROM.commit();
  EEPROM.end();
  KLog.println("System enabled saved to EEPROM");
}

void loadSystemEnabledFromEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  uint8_t magic = 0;
  EEPROM.get(EEPROM_ADDR_MAGIC, magic);
  
  if (magic == EEPROM_MAGIC) {
    uint8_t stored = EEPROM.read(EEPROM_ADDR_SYSTEM);
    systemEnabled = stored <= 1 ? stored != 0 : true;
    KLog.print("System enabled loaded from EEPROM: ");
    KLog.println(systemEnabled);
  } else {
    systemEnabled = true;  // По умолчанию включена
    saveSystemEnabledToEEPROM();
  }
  EEPROM.end();
}

// Функции работы с настройками WiFi
void saveWiFiSettingsToEEPROM() {
  String json;
  DynamicJsonDocument doc(2048);
  doc["primarySSID"] = wifiSettings.primarySSID;
  doc["primaryPassword"] = wifiSettings.primaryPassword;
  doc["backupSSID"] = wifiSettings.backupSSID;
  doc["backupPassword"] = wifiSettings.backupPassword;
  doc["useBackup"] = wifiSettings.useBackup;
  doc["antennaTuning"] = wifiSettings.antennaTuning;
  serializeJson(doc, json);
  
  if (doc.overflowed() || !writeSettingsJson("wifi", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
}

void loadWiFiSettingsFromEEPROM() {
  String json = readSettingsJson("wifi");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      deserializeJson(doc, json);
      if (doc.containsKey("primarySSID")) wifiSettings.primarySSID = doc["primarySSID"].as<String>();
      if (doc.containsKey("primaryPassword")) wifiSettings.primaryPassword = doc["primaryPassword"].as<String>();
      if (doc.containsKey("backupSSID")) wifiSettings.backupSSID = doc["backupSSID"].as<String>();
      if (doc.containsKey("backupPassword")) wifiSettings.backupPassword = doc["backupPassword"].as<String>();
      if (doc.containsKey("useBackup")) wifiSettings.useBackup = doc["useBackup"];
      if (doc.containsKey("antennaTuning")) wifiSettings.antennaTuning = doc["antennaTuning"];
    }
  }
}


// Модемный сон на ESP32 с частью роутеров (в том числе Xiaomi) оставляет цикл живым,
// а радио мёртвым. Дальше страница не возвращается, пока свой сторож радиомодуля
// не даст «WDT (общий)». Здесь сон выключен, и пропавшая станция поднимается снова.
static void wifiKeepRadioAwake() {
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
}

static void startWifiAttempt(bool backup) {
  wifiUsingBackup = backup && wifiSettings.backupSSID.length();
  const String& ssid = wifiUsingBackup ? wifiSettings.backupSSID : wifiSettings.primarySSID;
  const String& pass = wifiUsingBackup ? wifiSettings.backupPassword : wifiSettings.primaryPassword;
  WiFi.disconnect(false, false);
  WiFi.mode(WIFI_STA);
  wifiKeepRadioAwake();
  if (ssid.length()) WiFi.begin(ssid.c_str(), pass.c_str());
  else WiFi.begin();
  wifiAttemptStarted = millis();
  Serial.printf("[WiFi] trying %s profile\n", wifiUsingBackup ? "backup" : "primary");
}

static bool wifiAssociationHealthy() {
  if (WiFi.getMode() != WIFI_STA) return true;
  if (WiFi.status() != WL_CONNECTED) return false;
  if (WiFi.localIP() == IPAddress((uint32_t)0)) return false;
  wifi_ap_record_t info;
  return esp_wifi_sta_get_ap_info(&info) == ESP_OK;
}

static bool isOtaPendingVerify() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t otaState;
  return running &&
         esp_ota_get_state_partition(running, &otaState) == ESP_OK &&
         otaState == ESP_OTA_IMG_PENDING_VERIFY;
}

static void otaSerialLine(const char* line) {
  // Всегда в Serial — даже при KOTEL_SERIAL_LOG=0 (диагностика OTA по USB).
  Serial.println(line);
  KLog.println(line);
}

void serviceWifiLink(unsigned long now) {
  if (updateProgress.isUpdating || WiFi.getMode() != WIFI_STA) return;
  if (wifiAssociationHealthy()) return;
  if (uint32_t(now - wifiAttemptStarted) < 25000UL) return;
  const bool hasBackup = wifiSettings.useBackup && wifiSettings.backupSSID.length();
  const bool tryBackup = hasBackup && (!wifiUsingBackup || !wifiSettings.primarySSID.length());
  noteLoopStage("wifi");
  esp_task_wdt_reset();
  startWifiAttempt(tryBackup);

}

// Функция подключения к WiFi с приоритетом
bool connectToWiFi() {
  // Сначала пытаемся подключиться к основному WiFi (даже при слабом сигнале)
  if (wifiSettings.primarySSID.length() > 0) {
    
    WiFi.mode(WIFI_STA);
    wifiKeepRadioAwake();
    WiFi.begin(wifiSettings.primarySSID.c_str(), wifiSettings.primaryPassword.c_str());
    
    // Увеличенное количество попыток и таймаут для надежности
    int attempts = 0;
    int maxAttempts = 30;  // 30 попыток по 1 секунде = 30 секунд
    unsigned long lastCheckTime = millis();
    
    while (WiFi.status() != WL_CONNECTED && attempts < maxAttempts) {
      unsigned long now = millis();
      servicePumpBootWindow();
      // Неблокирующая задержка 1 секунда с yield()
      if (now - lastCheckTime >= 1000 || now < lastCheckTime) {
        lastCheckTime = now;
        KLog.print(".");
        attempts++;
        
        // Периодически проверяем статус
        if (attempts % 5 == 0) {
          KLog.print(" [");
          KLog.print(attempts);
          KLog.print("/");
          KLog.print(maxAttempts);
          KLog.println("]");
        }
      }
      yield();
      esp_task_wdt_reset();
    }
    
    if (WiFi.status() == WL_CONNECTED) {
      return true;
    } else {
    }
  }
  
  // Если основной не подключился, пробуем резервный
  if (wifiSettings.backupSSID.length() > 0) {
    
    WiFi.mode(WIFI_STA);
    wifiKeepRadioAwake();
    WiFi.begin(wifiSettings.backupSSID.c_str(), wifiSettings.backupPassword.c_str());
    
    int attempts = 0;
    int maxAttempts = 20;  // 20 секунд для резервного
    unsigned long lastCheckTime = millis();
    
    while (WiFi.status() != WL_CONNECTED && attempts < maxAttempts) {
      unsigned long now = millis();
      servicePumpBootWindow();
      // Неблокирующая задержка 1 секунда с yield()
      if (now - lastCheckTime >= 1000 || now < lastCheckTime) {
        lastCheckTime = now;
        KLog.print(".");
        attempts++;
      }
      yield();
      esp_task_wdt_reset();
    }
    
    if (WiFi.status() == WL_CONNECTED) {
      KLog.println("\nПодключено к резервному WiFi!");
      KLog.print("IP адрес: ");
      KLog.println(WiFi.localIP());
      return true;
    } else {
    }
  }
  
  return false;
}

// Функции работы с настройками NTP
void saveNTPSettingsToEEPROM() {
  String json;
  DynamicJsonDocument doc(2048);
  doc["enabled"] = ntpSettings.enabled;
  doc["server"] = ntpSettings.server;
  doc["timezone"] = ntpSettings.timezone;
  doc["updateInterval"] = ntpSettings.updateInterval;
  serializeJson(doc, json);
  
  if (doc.overflowed() || !writeSettingsJson("ntp", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
}

void loadNTPSettingsFromEEPROM() {
  String json = readSettingsJson("ntp");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      DeserializationError error = deserializeJson(doc, json);
      if (!error) {
        if (doc.containsKey("enabled")) ntpSettings.enabled = doc["enabled"];
        if (doc.containsKey("server")) ntpSettings.server = doc["server"].as<String>();
        if (doc.containsKey("timezone")) ntpSettings.timezone = doc["timezone"];
        if (doc.containsKey("updateInterval")) ntpSettings.updateInterval = doc["updateInterval"];
      } else {
        KLog.println("Error parsing NTP settings from EEPROM, using defaults");
        // Сохраняем настройки по умолчанию
        saveNTPSettingsToEEPROM();
      }
    } else {
      // Настройки не найдены, сохраняем по умолчанию
      KLog.println("NTP settings not found in EEPROM, saving defaults");
      saveNTPSettingsToEEPROM();
    }
  } else {
    // EEPROM не инициализирован, сохраняем настройки по умолчанию
    KLog.println("EEPROM not initialized, saving default NTP settings");
    saveNTPSettingsToEEPROM();
  }
}

// Сохранение настроек ML в EEPROM
void saveMLSettingsToEEPROM() {
  DynamicJsonDocument doc(2048);
  doc["enabled"] = mlSettings.enabled;
  doc["publishInterval"] = mlSettings.publishInterval;
  
  String json;
  serializeJson(doc, json);
  
  if (doc.overflowed() || !writeSettingsJson("ml", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
}

// Загрузка настроек ML из EEPROM
void loadMLSettingsFromEEPROM() {
  String json = readSettingsJson("ml");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      DeserializationError error = deserializeJson(doc, json);
      if (!error) {
        if (doc.containsKey("enabled")) mlSettings.enabled = doc["enabled"];
        if (doc.containsKey("publishInterval")) {
          int interval = doc["publishInterval"];
          if (interval >= 5 && interval <= 300) {  // Валидация: от 5 до 300 секунд
            mlSettings.publishInterval = interval;
          }
        }
      } else {
        KLog.println("Error parsing ML settings from EEPROM, using defaults");
        // Сохраняем настройки по умолчанию если ошибка парсинга
        saveMLSettingsToEEPROM();
      }
    } else {
      // Настройки не найдены, сохраняем по умолчанию (включено)
      KLog.println("ML settings not found in EEPROM, saving defaults (enabled=true)");
      saveMLSettingsToEEPROM();
    }
  } else {
    // EEPROM не инициализирован, сохраняем настройки по умолчанию
    KLog.println("EEPROM not initialized, saving default ML settings (enabled=true)");
    saveMLSettingsToEEPROM();
  }
}

// Сохранение настроек реле в EEPROM
void saveRelaySettingsToEEPROM() {
  esp_task_wdt_reset();
  DynamicJsonDocument doc(2048);
  doc["fanOffIsLow"] = relaySettings.fanOffIsLow;
  doc["pumpOffIsLow"] = relaySettings.pumpOffIsLow;
  doc["sensorsOffIsLow"] = relaySettings.sensorsOffIsLow;
  doc["circuit1Enabled"] = circuit1Enabled;
  doc["circuit2Enabled"] = circuit2Enabled;
  
  String json;
  serializeJson(doc, json);
  
  KLog.print("[Реле] Сохранение в EEPROM: ");
  KLog.println(json);
  
  if (doc.overflowed() || !writeSettingsJson("relay", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
}

// Загрузка настроек реле из EEPROM
void loadRelaySettingsFromEEPROM() {
  String json = readSettingsJson("relay");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      DeserializationError error = deserializeJson(doc, json);
      if (!error) {
        KLog.print("[Реле] Загружено из EEPROM: ");
        KLog.println(json);
        if (doc.containsKey("fanOffIsLow")) {
          relaySettings.fanOffIsLow = doc["fanOffIsLow"].as<bool>();
          KLog.print("[Реле] fanOffIsLow загружено: ");
          KLog.println(relaySettings.fanOffIsLow ? "true" : "false");
        }
        if (doc.containsKey("pumpOffIsLow")) {
          relaySettings.pumpOffIsLow = doc["pumpOffIsLow"].as<bool>();
          KLog.print("[Реле] pumpOffIsLow загружено: ");
          KLog.println(relaySettings.pumpOffIsLow ? "true" : "false");
        }
        if (doc.containsKey("sensorsOffIsLow")) {
          relaySettings.sensorsOffIsLow = doc["sensorsOffIsLow"].as<bool>();
          KLog.print("[Реле] sensorsOffIsLow загружено: ");
          KLog.println(relaySettings.sensorsOffIsLow ? "true" : "false");
        }
        if (doc.containsKey("circuit1Enabled")) {
          circuit1Enabled = doc["circuit1Enabled"].as<bool>();
        }
        if (doc.containsKey("circuit2Enabled")) {
          circuit2Enabled = doc["circuit2Enabled"].as<bool>();
        }
        KLog.println("[Реле] Настройки успешно загружены из EEPROM");
      } else {
        KLog.print("[Реле] Ошибка парсинга из EEPROM: ");
        KLog.println(error.c_str());
        KLog.println("[Реле] Используются настройки по умолчанию");
        saveRelaySettingsToEEPROM();
      }
    } else {
      KLog.println("Relay settings not found in EEPROM, saving defaults");
      saveRelaySettingsToEEPROM();
    }
  } else {
    KLog.println("EEPROM not initialized, saving default relay settings");
    saveRelaySettingsToEEPROM();
  }
}

// Сохранение настроек комфорт в EEPROM
void saveComfortSettingsToEEPROM() {
  DynamicJsonDocument doc(2048);
  doc["targetHomeTemp"] = comfortSettings.targetHomeTemp;
  doc["minBoilerTemp"] = comfortSettings.minBoilerTemp;
  doc["maxBoilerTemp"] = comfortSettings.maxBoilerTemp;
  doc["waitTemp"] = comfortSettings.waitTemp;
  doc["catchUpTemp"] = comfortSettings.catchUpTemp;
  doc["waitCoolingTime"] = comfortSettings.waitCoolingTime;
  doc["waitAfterHeating1Time"] = comfortSettings.waitAfterHeating1Time;
  doc["waitAfterReductionTime"] = comfortSettings.waitAfterReductionTime;
  doc["inertiaCheckInterval"] = comfortSettings.inertiaCheckInterval;
  doc["hysteresisOn"] = comfortSettings.hysteresisOn;
  doc["hysteresisOff"] = comfortSettings.hysteresisOff;
  doc["hysteresisBoiler"] = comfortSettings.hysteresisBoiler;
  doc["warningTemp"] = comfortSettings.warningTemp;
  
  String json;
  serializeJson(doc, json);
  
  if (doc.overflowed() || !writeSettingsJson("comfort", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
}

// Загрузка настроек комфорт из EEPROM
void loadComfortSettingsFromEEPROM() {
  String json = readSettingsJson("comfort");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      DeserializationError error = deserializeJson(doc, json);
      if (!error) {
        if (doc.containsKey("targetHomeTemp")) {
          float val = doc["targetHomeTemp"];
          if (val >= 20 && val <= 28) comfortSettings.targetHomeTemp = val;
        }
        if (doc.containsKey("minBoilerTemp")) {
          float val = doc["minBoilerTemp"];
          if (val >= 40 && val <= 80) comfortSettings.minBoilerTemp = val;
        }
        if (doc.containsKey("maxBoilerTemp")) {
          float val = doc["maxBoilerTemp"];
          if (val >= 40 && val <= 80) comfortSettings.maxBoilerTemp = val;
        }
        if (doc.containsKey("waitTemp")) {
          float val = doc["waitTemp"];
          if (val >= 50 && val <= 80) comfortSettings.waitTemp = val;
        }
        if (doc.containsKey("catchUpTemp")) {
          float val = doc["catchUpTemp"];
          if (val >= 20 && val <= 28) comfortSettings.catchUpTemp = val;
        }
        if (doc.containsKey("waitCoolingTime")) {
          int val = doc["waitCoolingTime"];
          if (val >= 5 && val <= 30) comfortSettings.waitCoolingTime = val;
        }
        if (doc.containsKey("waitAfterHeating1Time")) {
          int val = doc["waitAfterHeating1Time"];
          if (val >= 10 && val <= 60) comfortSettings.waitAfterHeating1Time = val;
        }
        if (doc.containsKey("waitAfterReductionTime")) {
          int val = doc["waitAfterReductionTime"];
          if (val >= 10 && val <= 60) comfortSettings.waitAfterReductionTime = val;
        }
        if (doc.containsKey("inertiaCheckInterval")) {
          int val = doc["inertiaCheckInterval"];
          if (val >= 1 && val <= 15) comfortSettings.inertiaCheckInterval = val;
        }
        if (doc.containsKey("hysteresisOn")) {
          float val = doc["hysteresisOn"];
          if (val >= 0.1 && val <= 2.0) comfortSettings.hysteresisOn = val;
        }
        if (doc.containsKey("hysteresisOff")) {
          float val = doc["hysteresisOff"];
          if (val >= 0.1 && val <= 2.0) comfortSettings.hysteresisOff = val;
        }
        if (doc.containsKey("hysteresisBoiler")) {
          float val = doc["hysteresisBoiler"];
          if (val >= 0.5 && val <= 5.0) comfortSettings.hysteresisBoiler = val;
        }
        if (doc.containsKey("warningTemp")) {
          float val = doc["warningTemp"];
          if (val >= 80 && val <= 90) comfortSettings.warningTemp = val;
        }
      }
    }
  }
}

// Сохранение режима работы в EEPROM
void saveWorkModeToEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.put(EEPROM_ADDR_WORKMODE, workMode);
  EEPROM.commit();
  EEPROM.end();
}

// Загрузка режима работы из EEPROM
void loadWorkModeFromEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  uint8_t magic = 0;
  EEPROM.get(EEPROM_ADDR_MAGIC, magic);
  
  if (magic == EEPROM_MAGIC) {
    int mode = 0;
    EEPROM.get(EEPROM_ADDR_WORKMODE, mode);
    if (mode == 0 || mode == 1) {
      workMode = mode;
      KLog.print("[Boot] Work mode loaded from EEPROM: ");
      KLog.println(workMode == 0 ? "Авто" : "Комфорт");
    } else {
      workMode = 0;  // По умолчанию Авто
      KLog.println("[Boot] Invalid work mode in EEPROM, using default: Авто");
    }
  } else {
    workMode = 0;  // По умолчанию Авто
    KLog.println("[Boot] EEPROM not initialized, using default work mode: Авто");
  }
  EEPROM.end();
}

// Сохранение счетчика перезагрузок в EEPROM
void saveBootCountToEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.put(EEPROM_ADDR_MAGIC, (uint8_t)EEPROM_MAGIC);
  EEPROM.put(EEPROM_ADDR_BOOT_COUNT, bootCount);
  EEPROM.commit();
  EEPROM.end();
  KLog.print("[Boot] Boot count saved to EEPROM: ");
  KLog.println(bootCount);
}

// Загрузка счетчика перезагрузок из EEPROM
void loadBootCountFromEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  uint8_t magic = 0;
  EEPROM.get(EEPROM_ADDR_MAGIC, magic);
  
  if (magic == EEPROM_MAGIC) {
    EEPROM.get(EEPROM_ADDR_BOOT_COUNT, bootCount);
    if (bootCount == UINT32_MAX) bootCount = 0;
    KLog.print("[Boot] Boot count loaded from EEPROM: ");
    KLog.println(bootCount);
  } else {
    bootCount = 0;
    KLog.println("[Boot] EEPROM not initialized, starting boot count from 0");
  }
  EEPROM.end();
}

// Преобразование причины перезагрузки в строку
String getResetReasonString() {
  esp_reset_reason_t reason = esp_reset_reason();
  switch (reason) {
    case ESP_RST_POWERON: return "Включение питания";
    case ESP_RST_EXT: return "Внешний сброс";
    case ESP_RST_SW: return "Программный сброс";
    case ESP_RST_PANIC: return "Паника/Сбой";
    case ESP_RST_INT_WDT: return "WDT (внутренний)";
    case ESP_RST_TASK_WDT: return "WDT (задача)";
    case ESP_RST_WDT: return "WDT (общий)";
    case ESP_RST_DEEPSLEEP: return "Глубокий сон";
    case ESP_RST_BROWNOUT: return "Просадка питания";
    case ESP_RST_SDIO: return "SDIO сброс";
    default: return "Неизвестно";
  }
}

// Загрузка журнала перезагрузок из EEPROM
void loadBootLogFromEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(EEPROM_ADDR_BOOT_LOG, bootLog);
  
  // Находим индекс последней записи
  bootLogWriteIndex = 0;
  for (int i = 0; i < BOOT_LOG_MAX_ENTRIES; i++) {
    if (bootLog[i].bootCount == UINT32_MAX || bootLog[i].reason[0] == char(0xff)) bootLog[i].valid = false;
    if (bootLog[i].valid) {
      bootLogWriteIndex = (i + 1) % BOOT_LOG_MAX_ENTRIES;
    }
  }
  EEPROM.end();
}

// Сохранение записи в журнал перезагрузок
void saveBootLogEntry() {
  EEPROM.begin(EEPROM_SIZE);
  BootLogEntry entry;
  entry.bootCount = bootCount;
  entry.timestamp = (ntpSettings.enabled && timeClient.isTimeSet()) ? timeClient.getEpochTime() : 0;
  lastResetReason.toCharArray(entry.reason, sizeof(entry.reason));
  entry.valid = true;
  
  // Записываем в текущую позицию
  bootLog[bootLogWriteIndex] = entry;
  EEPROM.put(EEPROM_ADDR_BOOT_LOG + bootLogWriteIndex * BOOT_LOG_ENTRY_SIZE, entry);
  EEPROM.commit();
  
  // Увеличиваем индекс (циклический буфер)
  bootLogWriteIndex = (bootLogWriteIndex + 1) % BOOT_LOG_MAX_ENTRIES;
  
  KLog.print("[Boot] Log entry saved: bootCount=");
  KLog.print(entry.bootCount);
  KLog.print(", reason=");
  KLog.println(entry.reason);
  EEPROM.end();
}

// API: Получение журнала перезагрузок
void handleBootLog() {
  DynamicJsonDocument doc(4096);
  JsonArray entries = doc.createNestedArray("entries");
  
  // Собираем все валидные записи
  for (int i = 0; i < BOOT_LOG_MAX_ENTRIES; i++) {
    if (bootLog[i].valid) {
      JsonObject entry = entries.createNestedObject();
      entry["bootCount"] = bootLog[i].bootCount;
      entry["timestamp"] = bootLog[i].timestamp;
      entry["reason"] = bootLog[i].reason;
      
      // Форматируем дату/время если доступно
      if (bootLog[i].timestamp > 0) {
        time_t t = bootLog[i].timestamp;
        struct tm *timeInfo = localtime(&t);
        char timeStr[20];
        strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", timeInfo);
        entry["datetime"] = timeStr;
      } else {
        entry["datetime"] = "N/A";
      }
    }
  }
  
  doc["total"] = entries.size();
  doc["currentBootCount"] = bootCount;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Сброс счетчика перезагрузок
void handleBootCountReset() {
  bootCount = 0;
  saveBootCountToEEPROM();
  
  // Очищаем журнал
  EEPROM.begin(EEPROM_SIZE);
  for (int i = 0; i < BOOT_LOG_MAX_ENTRIES; i++) {
    bootLog[i].valid = false;
    EEPROM.put(EEPROM_ADDR_BOOT_LOG + i * BOOT_LOG_ENTRY_SIZE, bootLog[i]);
  }
  EEPROM.commit();
  EEPROM.end();
  bootLogWriteIndex = 0;
  
  DynamicJsonDocument doc(128);
  doc["success"] = true;
  doc["bootCount"] = bootCount;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
  
  KLog.println("[Boot] Boot count and log reset to 0");
}

// API: Журнал событий (JSON)
void handleEventsGet() {
  DynamicJsonDocument doc(49152);
  JsonArray entries = doc.createNestedArray("entries");
  for (int i = 0; i < EVENT_LOG_MAX_ENTRIES; i++) {
    int idx = (eventLogWriteIndex + i) % EVENT_LOG_MAX_ENTRIES;
    if (!eventLog[idx].valid || eventLog[idx].eventType[0] == '\0') {
      continue;
    }
    JsonObject entry = entries.createNestedObject();
    entry["timestamp"] = eventLog[idx].timestamp;
    entry["type"] = eventLog[idx].eventType;
    entry["details"] = eventLog[idx].details;
    if (eventLog[idx].timestamp > 0) {
      time_t t = eventLog[idx].timestamp;
      struct tm *timeInfo = localtime(&t);
      char timeStr[20];
      strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", timeInfo);
      entry["datetime"] = timeStr;
    } else {
      entry["datetime"] = "N/A";
    }
    if (eventLog[idx].details[0]) {
      entry["text"] = eventLog[idx].details;
    } else {
      entry["text"] = eventLog[idx].eventType;
    }
  }
  doc["total"] = entries.size();
  doc["max"] = EVENT_LOG_MAX_ENTRIES;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Журнал событий (текст для скачивания)
void handleEventsTxt() {
  String body;
  body.reserve(4096);
  body += "# Журнал событий котла\n";
  for (int i = 0; i < EVENT_LOG_MAX_ENTRIES; i++) {
    int idx = (eventLogWriteIndex + i) % EVENT_LOG_MAX_ENTRIES;
    if (!eventLog[idx].valid || eventLog[idx].eventType[0] == '\0') {
      continue;
    }
    char dt[24] = "---- -- -- --:--:--";
    if (eventLog[idx].timestamp > 0) {
      time_t t = eventLog[idx].timestamp;
      struct tm* timeInfo = localtime(&t);
      if (timeInfo) {
        strftime(dt, sizeof(dt), "%Y-%m-%d %H:%M:%S", timeInfo);
      }
    }
    body += dt;
    body += " | ";
    body += eventLog[idx].details[0] ? eventLog[idx].details : eventLog[idx].eventType;
    body += '\n';
  }
  server.sendHeader("Content-Disposition", "attachment; filename=\"kotel-events.txt\"");
  server.send(200, "text/plain; charset=utf-8", body);
}

// API: Очистка журнала событий
void handleEventsClear() {
  for (int i = 0; i < EVENT_LOG_MAX_ENTRIES; i++) {
    eventLog[i].valid = false;
    eventLog[i].timestamp = 0;
    eventLog[i].eventType[0] = '\0';
    eventLog[i].details[0] = '\0';
  }
  eventLogWriteIndex = 0;
  // Commit an empty generation before removing older history.
  eventLogDirty = true;
  saveEventLogToSpiffs();
  if (!eventLogSaveError) {
    if (SPIFFS.exists(journal::legacyPath) && !SPIFFS.remove(journal::legacyPath))
      eventLogSaveError = true;
    else
      saveEventLogToSpiffs(); // Empty both slots, including the fallback.
  }
  server.send(eventLogSaveError ? 500 : 200, "application/json",
              eventLogSaveError ? R"({"success":false})" : R"({"success":true})");
}

// Функция логирования событий (RAM + SPIFFS, переживает сброс питания)
void logEvent(const char* eventType, const char* details) {
  EventLogEntry entry = {};
  entry.timestamp = (ntpSettings.enabled && timeClient.isTimeSet()) ? timeClient.getEpochTime() : 0;
  strncpy(entry.eventType, eventType, sizeof(entry.eventType) - 1);
  entry.eventType[sizeof(entry.eventType) - 1] = '\0';
  strncpy(entry.details, details ? details : "", sizeof(entry.details) - 1);
  entry.details[sizeof(entry.details) - 1] = '\0';
  entry.valid = true;
  
  eventLog[eventLogWriteIndex] = entry;
  eventLogWriteIndex = (eventLogWriteIndex + 1) % EVENT_LOG_MAX_ENTRIES;
  eventLogDirty = true;
  
  // Group frequent transitions and startup messages. Preserve urgent events immediately.
  bool defer = !strcmp(eventType, "FAN") || !strcmp(eventType, "PUMP") ||
               !strcmp(eventType, "SENSOR_POWER") || !strcmp(eventType, "LOOP") || !strcmp(eventType, "SETPOINT") || !strcmp(eventType, "CIRC") ||
               !strcmp(eventType, "BOOT") || !strcmp(eventType, "SETTINGS_MIGRATE");
  if (!defer && !eventLogSaveError) saveEventLogToSpiffs();
  KLog.print("[Event] ");
  KLog.print(eventType);
  KLog.print(": ");
  KLog.println(details ? details : "");
}

void saveEventLogToSpiffs() {
  eventLogSaveError = !eventStore.save(SPIFFS, eventLog, eventLogWriteIndex);
  eventLogDirty = eventLogSaveError;
  lastEventLogFlush = millis();
}

void loadEventLogFromSpiffs() {
  eventStore.load(SPIFFS, eventLog, eventLogWriteIndex);
  if (eventStore.recovered) Serial.println("[Journal] Damaged history, using readable records");
}

// График подачи: последние 4 часа на самом котле.
// Точка раз в минуту живёт в RAM и раз в минуту дописывается в SPIFFS,
// чтобы перезагрузка и выключенный телефон не стирали историю.
static const uint16_t CHART_CAP = 240;
static const uint32_t CHART_STEP_SEC = 60;
static const uint32_t CHART_WINDOW_SEC = 4UL * 3600UL;
static const char* CHART_PATH = "/chart.bin";
struct __attribute__((packed)) ChartSample {
  uint32_t t;          // unix UTC
  int16_t supplyX10;
  int16_t setX10;
};
ChartSample chartBuf[CHART_CAP];
uint16_t chartHead = 0;
uint16_t chartCount = 0;
bool chartDirty = false;
unsigned long lastChartFlush = 0;
uint32_t lastChartSlot = 0;
bool chartHasGood = false;
float chartLastGood = 0.0f;
bool chartHasPending = false;
float chartPending = 0.0f;
uint32_t chartPendingAt = 0;

uint32_t chartUtc() {
  if (!ntpSettings.enabled || !timeClient.isTimeSet()) {
    return 0;
  }
  int32_t utc = (int32_t)timeClient.getEpochTime() - (int32_t)ntpSettings.timezone * 3600;
  if (utc < 1700000000L) {
    return 0;
  }
  return (uint32_t)utc;
}

void chartPush(uint32_t t, float supply, float setp) {
  ChartSample sample;
  sample.t = t;
  sample.supplyX10 = (int16_t)lroundf(supply * 10.0f);
  sample.setX10 = (int16_t)lroundf(setp * 10.0f);
  chartBuf[chartHead] = sample;
  chartHead = (uint16_t)((chartHead + 1) % CHART_CAP);
  if (chartCount < CHART_CAP) {
    chartCount++;
  }
  chartDirty = true;
}

void saveChartToSpiffs() {
  if (!SPIFFS.begin(false)) {
    return;
  }
  File f = SPIFFS.open(CHART_PATH, FILE_WRITE);
  if (!f) {
    return;
  }
  uint8_t hdr[8] = {'C', 'H', 'T', '1', 0, 0, 0, 0};
  memcpy(hdr + 4, &chartCount, sizeof(chartCount));
  f.write(hdr, sizeof(hdr));
  for (uint16_t i = 0; i < chartCount; i++) {
    if ((i & 15) == 0) {
      esp_task_wdt_reset();
    }
    uint16_t idx = (uint16_t)((chartHead + CHART_CAP - chartCount + i) % CHART_CAP);
    f.write((const uint8_t*)&chartBuf[idx], sizeof(ChartSample));
  }
  f.close();
}

void loadChartFromSpiffs() {
  chartHead = 0;
  chartCount = 0;
  chartDirty = false;
  chartHasGood = false;
  chartHasPending = false;
  lastChartSlot = 0;
  if (!SPIFFS.exists(CHART_PATH)) {
    return;
  }
  File f = SPIFFS.open(CHART_PATH, FILE_READ);
  if (!f) {
    return;
  }
  uint8_t hdr[8];
  if (f.read(hdr, sizeof(hdr)) != sizeof(hdr) || memcmp(hdr, "CHT1", 4) != 0) {
    f.close();
    return;
  }
  uint16_t count = 0;
  memcpy(&count, hdr + 4, sizeof(count));
  if (count > CHART_CAP) {
    count = CHART_CAP;
  }
  for (uint16_t i = 0; i < count; i++) {
    ChartSample sample;
    if (f.read((uint8_t*)&sample, sizeof(sample)) != sizeof(sample)) {
      break;
    }
    if (sample.t < 1700000000UL) {
      continue;
    }
    chartBuf[chartHead] = sample;
    chartHead = (uint16_t)((chartHead + 1) % CHART_CAP);
    if (chartCount < CHART_CAP) {
      chartCount++;
    }
  }
  f.close();
  if (chartCount > 0) {
    uint16_t last = (uint16_t)((chartHead + CHART_CAP - 1) % CHART_CAP);
    lastChartSlot = chartBuf[last].t / CHART_STEP_SEC;
    chartLastGood = chartBuf[last].supplyX10 / 10.0f;
    chartHasGood = true;
  }
  KLog.print("[Chart] loaded ");
  KLog.println(chartCount);
}

void serviceChart(unsigned long now) {
  static unsigned long lastTry = 0;
  unsigned long since = (lastTry == 0) ? 999999UL :
    ((now >= lastTry) ? (now - lastTry) : (ULONG_MAX - lastTry + now));
  if (since >= 5000UL) {
    lastTry = now;
    uint32_t utc = chartUtc();
    if (utc != 0 && supplyAvailable()) {
      uint32_t slot = utc / CHART_STEP_SEC;
      if (slot != lastChartSlot) {
        float temp = supplyTemp;
        bool take = true;
        if (chartHasGood && fabsf(temp - chartLastGood) > 12.0f) {
          if (chartHasPending && fabsf(temp - chartPending) <= 3.0f &&
              utc - chartPendingAt < 180UL) {
            chartHasPending = false;
            chartLastGood = temp;
          } else {
            chartPending = temp;
            chartPendingAt = utc;
            chartHasPending = true;
            take = false;
          }
        } else {
          chartHasPending = false;
          chartLastGood = temp;
          chartHasGood = true;
        }
        if (take) {
          chartPush(utc, temp, setpoint);
          lastChartSlot = slot;
        }
      }
    }
  }
  unsigned long sinceFlush = (lastChartFlush == 0) ? 999999UL :
    ((now >= lastChartFlush) ? (now - lastChartFlush) : (ULONG_MAX - lastChartFlush + now));
  if (chartDirty && sinceFlush >= 60000UL) {
    saveChartToSpiffs();
    chartDirty = false;
    lastChartFlush = now;
  }
}

void handleHistory() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  server.sendContent("{\"step\":60,\"points\":[");
  uint32_t utc = chartUtc();
  uint32_t cutoff = (utc > CHART_WINDOW_SEC) ? (utc - CHART_WINDOW_SEC) : 0;
  bool first = true;
  char buf[80];
  for (uint16_t i = 0; i < chartCount; i++) {
    if ((i & 15) == 0) {
      esp_task_wdt_reset();
    }
    uint16_t idx = (uint16_t)((chartHead + CHART_CAP - chartCount + i) % CHART_CAP);
    ChartSample sample = chartBuf[idx];
    if (cutoff != 0 && sample.t < cutoff) {
      continue;
    }
    int supply = sample.supplyX10;
    int setp = sample.setX10;
    snprintf(buf, sizeof(buf), "%s{\"t\":%lu,\"s\":%d.%01d,\"p\":%d.%01d}",
             first ? "" : ",",
             (unsigned long)sample.t,
             supply / 10, abs(supply % 10),
             setp / 10, abs(setp % 10));
    server.sendContent(buf);
    first = false;
  }
  server.sendContent("]}");
}

// Сохранение статистики вентилятора в EEPROM
void saveFanStatsToEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.put(EEPROM_ADDR_FAN_STATS, fanStats);
  EEPROM.commit();
  EEPROM.end();
}

// Загрузка статистики вентилятора из EEPROM
void loadFanStatsFromEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(EEPROM_ADDR_FAN_STATS, fanStats);
  // Проверяем валидность
  if (fanStats.totalWorkTime > 1000000000UL) {  // Нереалистичное значение
    fanStats.totalWorkTime = 0;
    fanStats.dailyWorkTime = 0;
    fanStats.lastDayReset = 0;
    fanStats.cycleCount = 0;
    fanStats.dailyCycleCount = 0;
  }
  EEPROM.end();
}

static float ignitionHeatC(bool* fromBoiler);

// Функция запуска розжига
void startIgnition() {
  if (boilerExtinguished || systemState == "КОТЕЛ_ПОГАС" || systemState == "ОШИБКА_РОЗЖИГА" ||
      systemState == "COAL_BURNED" || systemState == "HEATING_TIMEOUT") {
    boilerExtinguished = false;
    systemEnabled = true;
    pumpCoastActive = false;
    pumpCoastStartTime = 0;
    pumpStableSince = 0;
    saveSystemEnabledToEEPROM();
    ignitionInProgress = true;
    ignitionStartTime = millis();
    ignitionStartTemp = supplyTemp;
    setFanDesired(true);
    systemState = "РОЗЖИГ";
    
    char details[50];
    bool fromBoiler = false;
    float heatNow = ignitionHeatC(&fromBoiler);
    if (fromBoiler) snprintf(details, sizeof(details), "подача %.1f котёл %.1f", supplyTemp, heatNow);
    else snprintf(details, sizeof(details), "подача %.1f", supplyTemp);
    logEvent("IGNITION_STARTED", details);
    armIgnitionPumpHold();
    
    // Публикация в MQTT
    if (mqttSettings.enabled && mqttClient.connected()) {
      String topic = mqttSettings.prefix + "/event/boiler_ignition_started";
      mqttClient.publish(topic.c_str(), details, false);
    }
    queueSystemEnabledMqtt();
    
    KLog.println("[Котел] Розжиг начат");
  }
}

// Проверка погасания котла
void checkBoilerExtinguished(unsigned long now) {
  if (!supplyGuard.seen || uint32_t(now - supplyGuard.lastGood) > SupplyGuard::sampleGapMs) return;
  if (!fanState || boilerExtinguished) {
    return;
  }
  
  // Если вентилятор только что включился
  if (fanStartTime == 0) {
    beginFanCycle(now);
    return;
  }
  
  // Обновляем максимальную температуру
  if (isSupplyTempValid() && supplyTemp > maxTempDuringFan) {
    maxTempDuringFan = supplyTemp;
  }
  
  // Проверяем время работы вентилятора
  unsigned long fanWorkTime = controlElapsed(millis(), fanStartTime);
  
  if (fanWorkTime >= autoSettings.extinguishMinutes * 60000UL) {
    // Проверяем тренд температуры
    int trend = getTemperatureTrend(&supplyHistory);
    
    // Если температура падает
    if (trend == -1) {
      float tempDrop = maxTempDuringFan - supplyTemp;
      
      // Если температура упала на заданное значение
      if (tempDrop >= BOILER_EXTINGUISHED_TEMP_DROP) {
        const float peak = maxTempDuringFan;
        boilerExtinguished = true;
        setFanDesired(false);
        systemState = "КОТЕЛ_ПОГАС";
        
        char details[50];
        snprintf(details, sizeof(details), "Пик %.1f -> %.1f C, вент %lu мин", peak, supplyTemp, fanWorkTime / 60000UL);
        logEvent("BOILER_EXTINGUISHED", details);
        
        // Публикация в MQTT
        if (mqttSettings.enabled && mqttClient.connected()) {
          String topic = mqttSettings.prefix + "/event/boiler_extinguished";
          mqttClient.publish(topic.c_str(), details, false);
        }
        
        // Мягкое выключение: вентилятор стоп, насос на выбеге до стабилизации
        applySystemEnable(false, "extinguished");
        
        KLog.print("[Котел] Обнаружено погасание! Падение температуры: ");
        KLog.print(tempDrop);
        KLog.println("°C");
      }
    }
  }
}

// Проверка прогресса розжига
void checkIgnitionProgress(unsigned long now) {
  if (supplyGuard.fault || otaSafeMode) return;
  if (!ignitionInProgress) {
    return;
  }
  
  if (systemEnabled && !coalFeedingActive) setFanDesired(true);
  // MQTT and the encoder can start ignition after loop() sampled its clock.
  now = millis();
  unsigned long ignitionElapsed = controlElapsed(now, ignitionStartTime);
  float tempIncrease = supplyTemp - ignitionStartTemp;
  
  // Проверяем успешность розжига
  if (supplyAvailable() && tempIncrease >= IGNITION_TEMP_INCREASE) {
    // Розжиг успешен
    ignitionInProgress = false;
    systemState = "HEATING";
    heatingStartTime = now;
    heatProgress.begin(supplyTemp);
    beginFanCycle(now);  // новый цикл детекции погасания после успеха
    
    char details[50];
    snprintf(details, sizeof(details), "Успех за %lu мин, +%.1f°C", ignitionElapsed / 60000, tempIncrease);
    logEvent("IGNITION_SUCCESS", details);
    
    // Публикация в MQTT
    if (mqttSettings.enabled && mqttClient.connected()) {
      String topic = mqttSettings.prefix + "/event/boiler_ignition_success";
      mqttClient.publish(topic.c_str(), details, false);
    }
    
    KLog.print("[Котел] Розжиг успешен! Температура повысилась на ");
    KLog.print(tempIncrease);
    KLog.println("°C");
    return;
  }
  
  // Проверяем таймаут (10-20 минут в зависимости от начальной температуры)
  unsigned long timeout = (ignitionStartTemp < 30.0 ? autoSettings.ignitionCold : autoSettings.ignitionWarm) * 60000UL;
  
  if (ignitionElapsed >= timeout) {
    // Розжиг неудачен
    ignitionInProgress = false;
    setFanDesired(false);
    systemState = "ОШИБКА_РОЗЖИГА";
    boilerExtinguished = true;
    
    char details[50];
    snprintf(details, sizeof(details), "Розжиг %lu с: %.1f -> %.1f C", ignitionElapsed / 1000UL, ignitionStartTemp, supplyTemp);
    logEvent("IGNITION_FAILED", details);
    
    // Публикация в MQTT
    if (mqttSettings.enabled && mqttClient.connected()) {
      String topic = mqttSettings.prefix + "/event/boiler_ignition_failed";
      mqttClient.publish(topic.c_str(), details, false);
    }
    
    applySystemEnable(false, "ignition_failed");
    
    KLog.print("[Котел] Розжиг неудачен! Таймаут. Температура повысилась только на ");
    KLog.print(tempIncrease);
    KLog.println("°C");
  }
}

// Настройка NTP клиента
void setupNTP() {
  if (!ntpSettings.enabled) return;
  static char host[256];
  ntpSettings.server.toCharArray(host, sizeof(host));
  timeClient.offsetSeconds = int32_t(ntpSettings.timezone) * 3600;
  const uint32_t seconds = constrain(ntpSettings.updateInterval, 60, 86400);
  esp_sntp_set_sync_interval(seconds * 1000UL);
  configTime(0, 0, host, "pool.ntp.org");
}

// Получение отформатированного времени
String getFormattedTime() {
  if (!ntpSettings.enabled || !timeClient.isTimeSet()) {
    return "--:--:--";
  }
  
  unsigned long epochTime = timeClient.getEpochTime();
  time_t rawTime = epochTime;
  struct tm *timeInfo = localtime(&rawTime);
  
  char timeStr[9];
  sprintf(timeStr, "%02d:%02d:%02d", timeInfo->tm_hour, timeInfo->tm_min, timeInfo->tm_sec);
  return String(timeStr);
}

// Получение отформатированной даты
String getFormattedDate() {
  if (!ntpSettings.enabled || !timeClient.isTimeSet()) {
    return "--.--.----";
  }
  
  unsigned long epochTime = timeClient.getEpochTime();
  time_t rawTime = epochTime;
  struct tm *timeInfo = localtime(&rawTime);
  
  char dateStr[11];
  sprintf(dateStr, "%02d.%02d.%04d", timeInfo->tm_mday, timeInfo->tm_mon + 1, timeInfo->tm_year + 1900);
  return String(dateStr);
}

// Валидность температуры подачи (не «замороженные» 0/85 DS18B20 и не мусор)
bool isSupplyTempValid() {
  return supplyGuard.seen && !supplyGuard.fault &&
         uint32_t(millis() - supplyGuard.lastGood) <= SupplyGuard::timeoutMs &&
         SupplyGuard::validReading(supplyTemp);
}

// При остановленном котле насосы крутятся, если улица ниже −5 °C
// или уличного датчика нет (не назначен, молчит, завис на 85 °C).
bool outdoorForcesPumps() {
  if (sensorMapping.outside.length() != 16) return true;
  if (!outsideFilter.fresh(millis()) || lastValidOutdoorTempTime == 0 || !isfinite(outdoorTemp)) return true;
  if (outdoorTemp >= 84.9f || outdoorTemp <= -50.0f || outdoorTemp >= 150.0f) return true;
  unsigned long now = millis();
  unsigned long age = (now >= lastValidOutdoorTempTime)
    ? (now - lastValidOutdoorTempTime)
    : (ULONG_MAX - lastValidOutdoorTempTime + now);
  if (age >= OUTDOOR_SENSOR_STALE_MS) return true;
  return outdoorTemp < PUMP_FROST_OUTDOOR_C;
}

// Same sensor as the web card "Подача": sensorMapping.supply -> supplyTemp.
static float ignitionHeatC(bool* fromBoiler) {
  if (fromBoiler) *fromBoiler = false;
  if (isSupplyTempValid()) return supplyTemp;
  return -100.0f;
}

void clearIgnitionPumpHold() {
  ignitionPumpHold = false;
  ignitionPump1Released = false;
  ignitionPump2AtMs = 0;
}

void armIgnitionPumpHold() {
  clearIgnitionPumpHold();
  if (outdoorForcesPumps()) { applyPumpCircuitOutputs(true, true); return; }
  bool pumpsWereOff = !pumpState && !pump2State;
  bool fromBoiler = false;
  float heat = ignitionHeatC(&fromBoiler);
  if (!pumpsWereOff) {
    logEvent("IGNITION", "насосы уже работают");
    return;
  }
  if (heat >= IGNITION_PUMP_TEMP_C) {
    ignitionPumpHold = true;
    return;
  }
  ignitionPumpHold = true;
  pumpCircuitApplyPending = false;
  applyPumpCircuitOutputs(false, false);
  char details[50];
  if (fromBoiler) snprintf(details, sizeof(details), "ждём 45, котёл %.1f", heat);
  else if (heat > -50.0f) snprintf(details, sizeof(details), "ждём 45, подача %.1f", heat);
  else snprintf(details, sizeof(details), "ждём 45, нет температуры");
  logEvent("IGNITION", details);
}

void serviceIgnitionPumps(unsigned long now) {
  if (!ignitionPumpHold) return;
  if (!circuit1Enabled && !circuit2Enabled) {
    logEvent("IGNITION", "контуры выкл");
    clearIgnitionPumpHold();
    return;
  }
  bool fromBoiler = false;
  float heat = ignitionHeatC(&fromBoiler);
  if (!ignitionPump1Released) {
    if (heat < IGNITION_PUMP_TEMP_C) return;
    ignitionPump1Released = true;
    ignitionPump2AtMs = now + IGNITION_PUMP2_DELAY_MS;
    char details[50];
    if (circuit1Enabled) {
      setPumpDesired(true);
      snprintf(details, sizeof(details), "насос 1, %.1f", heat);
      logEvent("IGNITION", details);
      if (!circuit2Enabled) clearIgnitionPumpHold();
    } else {
      setPump2Desired(true);
      snprintf(details, sizeof(details), "насос 2, %.1f", heat);
      logEvent("IGNITION", details);
      clearIgnitionPumpHold();
    }
    return;
  }
  if (circuit1Enabled && circuit2Enabled && now >= ignitionPump2AtMs) {
    setPump2Desired(true);
    bool b2 = false;
    float h2 = ignitionHeatC(&b2);
    char details[50];
    snprintf(details, sizeof(details), "насос 2 +30с, %.1f", h2);
    logEvent("IGNITION", details);
    clearIgnitionPumpHold();
  }
}

// Публикация статуса системы в MQTT (вызывать вне mqttCallback)
void publishSystemEnabledMqtt() {
  if (!mqttSettings.enabled || !mqttClient.connected()) {
    return;
  }
  const char* payload = systemEnabled ? "1" : "0";
  String enabledTopic = mqttSettings.prefix + "/simple/enabled";
  mqttClient.publish(enabledTopic.c_str(), payload, true);  // retain
  String systemTopic = mqttSettings.prefix + "/system";
  mqttClient.publish(systemTopic.c_str(), payload, true);
  systemEnabledMqttPending = false;
  KLog.print("[MQTT] systemEnabled published: ");
  KLog.println(payload);
}

// Отложенная публикация: PubSubClient нельзя надёжно publish() из mqttCallback
void queueSystemEnabledMqtt() {
  systemEnabledMqttPending = true;
}

// Разбор команд вкл/выкл от wqtt и др.
bool parseMqttOnOff(const String& message, bool& enableOut) {
  String cmd = message;
  cmd.trim();
  cmd.replace("\"", "");
  cmd.replace("'", "");
  cmd.toLowerCase();
  if (cmd == "1" || cmd == "on" || cmd == "enable" || cmd == "true" || cmd == "yes") {
    enableOut = true;
    return true;
  }
  if (cmd == "0" || cmd == "off" || cmd == "disable" || cmd == "false" || cmd == "no") {
    enableOut = false;
    return true;
  }
  return false;
}

// Запуск выбега насоса после выключения / при росте температуры
void startPumpCoast(const char* reason) {
  pumpCoastActive = true;
  pumpCoastStartTime = millis();
  pumpStableSince = 0;
  // Safety: принудительно включаем нужные насосы (оба, если контуры выкл)
  applyPumpCircuitOutputs(true, true);
  KLog.print("[Насос] Выбег/защита: ");
  KLog.println(reason ? reason : "start");
}

// Sticky soft-stop / extinguish states that block normal operation
bool isFaultStopState() {
  return boilerExtinguished ||
         systemState == "КОТЕЛ_ПОГАС" ||
         systemState == "ОШИБКА_РОЗЖИГА" ||
         systemState == "COAL_BURNED" ||
         systemState == "HEATING_TIMEOUT";
}

// Clear COAL_BURNED / HEATING_TIMEOUT latch without ignition protocol
bool clearSoftStopFaults(const char* source) {
  if (systemState != "COAL_BURNED" && systemState != "HEATING_TIMEOUT") {
    return false;
  }
  const char* prev = (systemState == "COAL_BURNED") ? "COAL_BURNED" : "HEATING_TIMEOUT";
  boilerExtinguished = false;
  ignitionInProgress = false;
  ignitionStartTime = 0;
  coalBurnedCheckStart = 0;
  heatingStartTime = 0;
  coalFeedingActive = false;
  systemState = "IDLE";
  KLog.print("[Система] Сброс soft-stop ");
  KLog.print(prev);
  KLog.print(" (");
  KLog.print(source ? source : "?");
  KLog.println(")");
  return true;
}

// Включение/выключение системы (веб, MQTT, погасание)
void applySystemEnable(bool enable, const char* source) {
  const char* src = source ? source : "unknown";
  
  if (enable) {
    // Soft-stop (уголь прогорел / таймаут): сброс latch + обычная работа, без принудительного розжига
    if (systemState == "COAL_BURNED" || systemState == "HEATING_TIMEOUT") {
      clearSoftStopFaults(src);
      systemEnabled = true;
      pumpCoastActive = false;
      pumpCoastStartTime = 0;
      pumpStableSince = 0;
      saveSystemEnabledToEEPROM();
      queueSystemEnabledMqtt();
      char details[48];
      snprintf(details, sizeof(details), "on via %s (soft-stop clear)", src);
      logEvent("SYSTEM_ENABLE", details);
      KLog.print("[Система] Включена после soft-stop (");
      KLog.print(src);
      KLog.println(") → обычная логика вентилятора");
      return;
    }

    if (boilerExtinguished || systemState == "КОТЕЛ_ПОГАС" || systemState == "ОШИБКА_РОЗЖИГА") {
      KLog.print("[Система] Вкл (");
      KLog.print(src);
      KLog.println(") при погасании → розжиг");
      startIgnition();
      char details[48];
      snprintf(details, sizeof(details), "on via %s (ignition)", src);
      logEvent("SYSTEM_ENABLE", details);
      queueSystemEnabledMqtt();
      return;
    }
    
    systemEnabled = true;
    pumpCoastActive = false;
    pumpCoastStartTime = 0;
    pumpStableSince = 0;
    saveSystemEnabledToEEPROM();
    queueSystemEnabledMqtt();
    char details[40];
    snprintf(details, sizeof(details), "on via %s", src);
    logEvent("SYSTEM_ENABLE", details);
    KLog.print("[Система] Включена (");
    KLog.print(src);
    KLog.println(")");
    return;
  }
  
  // --- Выключение (мягкое): вентилятор стоп, насос выбегает до стабилизации подачи ---
  clearIgnitionPumpHold();
  bool wasEnabled = systemEnabled;
  bool needCoast = wasEnabled && (
      fanState ||
      pumpState ||
      pump2State ||
      ignitionInProgress ||
      (isSupplyTempValid() && supplyTemp >= autoSettings.minTemp) ||
      systemState == "HEATING" ||
      systemState == "РОЗЖИГ" ||
      systemState == "HIGH_TEMP" ||
      systemState == "HEATING_TIMEOUT" ||
      systemState == "COAL_BURNED"
  );
  
  stopReason = strcmp(src, "ignition_failed") == 0 ? "ignition_failed" :
               strcmp(src, "extinguished") == 0 ? "extinguished" :
               strcmp(src, "coal_burned") == 0 ? "coal_burned" :
               strcmp(src, "heating_timeout") == 0 ? "heating_timeout" : "manual";
  systemEnabled = false;
  setFanDesired(false);
  
  // Останавливаем розжиг/подброс, но не сбрасываем историю трендов
  ignitionInProgress = false;
  ignitionStartTime = 0;
  coalFeedingActive = false;
  heatingStartTime = 0;
  
  saveSystemEnabledToEEPROM();
  
  // Погас, уголь, таймаут, срыв розжига — вентилятор стоп.
  // Горячая подача уходит в выбег. Холодная и без роста — насосы сразу стоп.
  if (isFaultStopState()) {
    bool supplyCold = !isSupplyTempValid() || supplyTemp < autoSettings.minTemp;
    int trend = getTemperatureTrend(&supplyHistory);
    if (supplyCold && trend != 1) {
      pumpCoastActive = false;
      pumpCoastStartTime = 0;
      pumpStableSince = 0;
      applyPumpCircuitOutputs(false, false);
      logEvent("PUMP", outdoorForcesPumps() ? "мороз: оба насоса вкл" : "стоп, подача холодная");
    } else {
      startPumpCoast(src);
      logEvent("PUMP", "выбег после остановки");
    }
  } else if (needCoast || (isSupplyTempValid() && supplyTemp >= PUMP_RISE_GUARD_MIN_TEMP && getTemperatureTrend(&supplyHistory) != 0)) {
    startPumpCoast(src);
  } else {
    pumpCoastActive = false;
    pumpCoastStartTime = 0;
    pumpStableSince = 0;
    applyPumpCircuitOutputs(false, false);
  }
  
  queueSystemEnabledMqtt();
  if (strcmp(src, "coal_burned") != 0 && strcmp(src, "heating_timeout") != 0 &&
      strcmp(src, "extinguished") != 0 && strcmp(src, "ignition_failed") != 0) {
    char details[40];
    snprintf(details, sizeof(details), "off via %s", src);
    logEvent("SYSTEM_DISABLE", details);
  }
  KLog.print("[Система] Выключена (");
  KLog.print(src);
  KLog.print("), выбег насоса: ");
  KLog.println(pumpCoastActive ? "да" : "нет");
}

// Логика насоса: обычный режим + выбег после выкл + защита при росте подачи + контуры
void updatePumpLogic(unsigned long now) {
  if (otaSafeMode) { forceOtaOutputs(); return; }
  if (outdoorForcesPumps()) {
    clearIgnitionPumpHold();
    manualPumpControl = manualPump2Control = false;
  }
  if (ignitionPumpHold) {
    serviceIgnitionPumps(now);
    return;
  }
  if (manualPumpControl && manualPump2Control) {
    return;
  }
  
  int supplyTrend = getTemperatureTrend(&supplyHistory);
  bool supplyValid = isSupplyTempValid();
  bool riseGuard = supplyValid && supplyTemp >= PUMP_RISE_GUARD_MIN_TEMP && supplyTrend == 1;
  bool frostPumps = outdoorForcesPumps();
  bool forceSafety = riseGuard || frostPumps;
  
  // В любом состоянии: рост подачи → насос обязателен (тлеющий котёл разгорелся)
  if (riseGuard) {
    if ((!pumpState && !pump2State) || !pumpCoastActive) {
      startPumpCoast("рост подачи");
    } else {
      pumpStableSince = 0;
      applyPumpCircuitOutputs(true, true);
    }
  }
  
  if (systemEnabled) {
    bool shouldPumpRun = false;
    
    // Оба контура выкл → циркуляция как при выкл системы (только safety)
    bool bothCircuitsOff = !circuit1Enabled && !circuit2Enabled;
    
    if (bothCircuitsOff && !forceSafety) {
      shouldPumpRun = false;
    } else if (supplyValid) {
      if (frostPumps) {
        shouldPumpRun = true;
      } else {
        if (fanState) {
          shouldPumpRun = true;
        } else if (supplyTemp >= autoSettings.minTemp) {
          shouldPumpRun = true;
        }
      }
    } else {
      // Нет валидной подачи — насосы ON (безопасность)
      shouldPumpRun = true;
    }
    
    if (forceSafety) {
      shouldPumpRun = true;
    }
    
    // Защита от застоя
    bool anyPumpOn = pumpState || pump2State;
    if (!shouldPumpRun && !anyPumpOn) {
      unsigned long timeSinceLastRun = (now >= lastPumpRunTime) ? (now - lastPumpRunTime) : (ULONG_MAX - lastPumpRunTime + now);
      if (timeSinceLastRun > PUMP_ANTI_STAGNATION_INTERVAL) {
        shouldPumpRun = true;
        lastPumpRunTime = now;
      }
    }
    
    if (shouldPumpRun && !anyPumpOn) {
      lastPumpRunTime = now;
    } else if (!shouldPumpRun && anyPumpOn) {
      unsigned long pumpRunTime = (now >= lastPumpRunTime) ? (now - lastPumpRunTime) : (ULONG_MAX - lastPumpRunTime + now);
      if (pumpRunTime < PUMP_ANTI_STAGNATION_DURATION) {
        shouldPumpRun = true;  // антизастой — ещё держим
      } else if (forceSafety) {
        shouldPumpRun = true;
      } else {
        shouldPumpRun = false;
      }
    }
    
    // При включённой системе выбег не нужен (кроме riseGuard)
    if (pumpCoastActive && !riseGuard) {
      pumpCoastActive = false;
      pumpCoastStartTime = 0;
      pumpStableSince = 0;
    }
    
    applyPumpCircuitOutputs(shouldPumpRun, forceSafety);
    return;
  }
  
  // --- Система выключена ---
  bool shouldPumpRun = false;
  
  if (frostPumps) {
    shouldPumpRun = true;
  }
  
  if (riseGuard) {
    shouldPumpRun = true;
  }
  
  if (pumpCoastActive) {
    unsigned long coastElapsed = (now >= pumpCoastStartTime)
      ? (now - pumpCoastStartTime)
      : (ULONG_MAX - pumpCoastStartTime + now);
    
    if (coastElapsed >= PUMP_COAST_MAX_MS && !riseGuard && !frostPumps) {
      pumpCoastActive = false;
      pumpStableSince = 0;
      KLog.println("[Насос] Выбег: достигнут максимум, останавливаем");
    } else {
      shouldPumpRun = true;
      
      if (!riseGuard && supplyTrend == 0) {
        if (pumpStableSince == 0) {
          pumpStableSince = now;
        } else {
          unsigned long stableElapsed = (now >= pumpStableSince)
            ? (now - pumpStableSince)
            : (ULONG_MAX - pumpStableSince + now);
          if (stableElapsed >= PUMP_STABLE_HOLD_MS && coastElapsed >= PUMP_COAST_MIN_MS) {
            pumpCoastActive = false;
            pumpStableSince = 0;
            if (!frostPumps && !riseGuard) {
              shouldPumpRun = false;
            }
            KLog.println("[Насос] Выбег: подача стабильна, останавливаем");
          }
        }
      } else if (supplyTrend != 0) {
        pumpStableSince = 0;
      }
    }
  }
  
  if (shouldPumpRun) {
    if (!pumpState && !pump2State) {
      lastPumpRunTime = now;
    }
  }
  
  applyPumpCircuitOutputs(shouldPumpRun, forceSafety);
}

// MQTT функции
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String topicStr = String(topic);
  String message = "";
  for (unsigned int i = 0; i < length; i++) {
    message += (char)payload[i];
  }
  
  
  // Обработка установки уставки
  String setpointTopic = mqttSettings.prefix + "/setpoint/set";
  if (topicStr == setpointTopic) {
    if (mqttClient.messageRetained()) {
      logEvent("SETPOINT", "MQTT retained ignored");
      return;
    }
    float newSetpoint = message.toFloat();
    if (newSetpoint >= 40 && newSetpoint <= 80) {
      setpoint = newSetpoint;
      autoSettings.setpoint = newSetpoint;
      saveAutoSettingsToEEPROM();
      char det[50];
      snprintf(det, sizeof(det), "MQTT set=%.1fC", setpoint);
      logEvent("SETPOINT", det);
      // Publish вне callback — через флаг в loop (см. setpointMqttPending)
      setpointMqttPending = true;
    }
  }
  
  // Обработка температуры в доме от ESP01
  if (topicStr == "home/esp01/temperature") {
    float newHomeTemp = message.toFloat();
    if (newHomeTemp >= -50 && newHomeTemp <= 50) {  // Валидация диапазона
      homeTemp = newHomeTemp;
      lastHomeTempUpdate = millis();  // Обновляем время последнего получения данных
      addToHistory(&homeHistory, newHomeTemp);
    }
  }
  
  // Обработка LWT статуса датчика температуры дома
  if (topicStr == "home/esp01/status") {
    message.toLowerCase();
    message.trim();
    if (message == "online") {
      homeTempSensorLWTOnline = true;
      KLog.println("[MQTT] Home temperature sensor LWT: online");
    } else if (message == "offline") {
      homeTempSensorLWTOnline = false;
      KLog.println("[MQTT] Home temperature sensor LWT: offline");
      // Если режим Комфорт и датчик стал offline, переключаемся на Авто и сохраняем
      if (workMode == 1) {
        KLog.println("[MQTT] Switching from Comfort to Auto mode due to sensor offline");
        workMode = 0;
        comfortState = "WAIT";
        comfortStateStartTime = 0;
        saveWorkModeToEEPROM();
      }
    }
  }
  
  // Обработка управления реле датчиков
  String sensorsRelayTopic = mqttSettings.prefix + "/sensors/reset";
  if (topicStr == sensorsRelayTopic) {
    if (message == "1" || message == "on" || message == "reset") {
      // Выключаем реле для сброса
      sensorsRelayState = false;
      int sensorsLevel = relaySettings.sensorsOffIsLow ? LOW : HIGH;
      digitalWrite(PIN_RELAY_SENSORS, sensorsLevel);
      sensorPowerChanged();
      sensorsResetPending = true;
      sensorsResetStartTime = millis();
      KLog.println("[MQTT] Sensors reset command received");
    } else if (message == "0" || message == "off") {
      // Выключаем реле
      sensorsRelayState = false;
      int sensorsLevel = relaySettings.sensorsOffIsLow ? LOW : HIGH;
      digitalWrite(PIN_RELAY_SENSORS, sensorsLevel);
      sensorPowerChanged();
      sensorsResetPending = false;
      KLog.println("[MQTT] Sensors relay off command received");
    }
  }
  
  // Обработка запуска розжига
  String ignitionStartTopic = mqttSettings.prefix + "/ignition/start";
  if (topicStr == ignitionStartTopic) {
    message.toLowerCase();
    message.trim();
    if (message == "1" || message == "on" || message == "start") {
      startIgnition();
      KLog.println("[MQTT] Ignition start command received");
    }
  }
  
  // Вкл/выкл системы:
  //   {prefix}/system/set
  //   {prefix}/simple/enabled/set  (как у уставки: simple/... + /set)
  String systemSetTopic = mqttSettings.prefix + "/system/set";
  String systemSetTopicAlt = mqttSettings.prefix + "/simple/enabled/set";
  if (topicStr == systemSetTopic || topicStr == systemSetTopicAlt) {
    bool enable = false;
    if (parseMqttOnOff(message, enable)) {
      applySystemEnable(enable, "mqtt");
      KLog.print("[MQTT] System ");
      KLog.println(enable ? "ON" : "OFF");
    } else {
      KLog.print("[MQTT] System set: unknown payload: ");
      KLog.println(message);
    }
  }

  // Контуры отопления
  String circuit1SetTopic = mqttSettings.prefix + "/circuit1/set";
  String circuit2SetTopic = mqttSettings.prefix + "/circuit2/set";
  if (topicStr == circuit1SetTopic) {
    bool enable = false;
    if (parseMqttOnOff(message, enable)) {
      if (!enable && outdoorForcesPumps()) { circuitsMqttPending = true; return; }
      circuit1Enabled = enable;
      // EEPROM.commit и MQTT publish — только из loop(), не из mqttCallback
      relaySettingsSavePending = true;
      circuitsMqttPending = true;
      queuePumpCircuitApply(pumpState || pump2State || pumpCoastActive, false);
      KLog.print("[MQTT] circuit1Enabled=");
      KLog.println(enable ? "1" : "0");
    }
  }
  if (topicStr == circuit2SetTopic) {
    bool enable = false;
    if (parseMqttOnOff(message, enable)) {
      if (!enable && outdoorForcesPumps()) { circuitsMqttPending = true; return; }
      circuit2Enabled = enable;
      relaySettingsSavePending = true;
      circuitsMqttPending = true;
      queuePumpCircuitApply(pumpState || pump2State || pumpCoastActive, false);
      KLog.print("[MQTT] circuit2Enabled=");
      KLog.println(enable ? "1" : "0");
    }
  }
}

// Only the resolver task may touch host/address until it signals completion.
// The MQTT client, credentials and boiler controls stay on the main task.
struct BrokerLookup {
  char host[256];
  IPAddress address;
  SemaphoreHandle_t ready = nullptr;
  bool pending = false;
  bool ok = false;
} brokerLookup;

static void resolveBroker(void*) {
  auto& job = brokerLookup;
  job.ok = WiFi.hostByName(job.host, job.address) == 1;
  xSemaphoreGive(job.ready);
  vTaskDelete(nullptr);
}

bool mqttConnect(const IPAddress* resolved = nullptr) {
  if (!mqttSettings.enabled) {
    return false;
  }
  
  if (mqttClient.connected()) {
    return true;
  }
  
  
  if (resolved) mqttClient.setServer(*resolved, mqttSettings.port);
  else mqttClient.setServer(mqttSettings.server.c_str(), mqttSettings.port);
  mqttClient.setCallback(mqttCallback);
  // Увеличиваем размер буфера для больших JSON сообщений (ML данные ~540 байт)
  mqttClient.setBufferSize(1024);  // Увеличено с 256 до 1024 байт
  mqttClient.setSocketTimeout(2);  // Таймаут 2 секунды вместо дефолтных 15
  
  // Генерация уникального clientId
  uint32_t chipId = 0;
  for(int i=0; i<17; i=i+8) {
    chipId |= ((ESP.getEfuseMac() >> (40 - i)) & 0xff) << i;
  }
  String clientId = "ESP32_Kotel_" + String(chipId, HEX);
  
  // LWT: только один will-топик в PubSubClient. Держим /status (совместимость) + зеркало /online=0 через app-publish.
  // При hang без обрыва TCP LWT сработает только после keepalive broker'а — потребителям нужен max-age по ts/state.
  String willTopic = mqttSettings.prefix + "/status";
  String willMessage = "offline";
  bool willRetain = true;
  int willQoS = 1;
  mqttClient.setKeepAlive(30);
  
  // Неблокирующее подключение с LWT и коротким таймаутом
  if (mqttClient.connect(clientId.c_str(), mqttSettings.user.c_str(), mqttSettings.password.c_str(),
                         willTopic.c_str(), willQoS, willRetain, willMessage.c_str())) {
    // Публикация статуса online с retain
    mqttClient.publish(willTopic.c_str(), "online", true);  // true = retain
    String onlineTopic = mqttSettings.prefix + "/online";
    mqttClient.publish(onlineTopic.c_str(), "1", true);
    
    // Публикация IP адреса при подключении (с retain)
    if (WiFi.status() == WL_CONNECTED) {
      String ipTopic = mqttSettings.prefix + "/simple/ip";
      mqttClient.publish(ipTopic.c_str(), WiFi.localIP().toString().c_str(), true);  // true = retain
    }
    
    // Подписка на уставку
    String setpointTopic = mqttSettings.prefix + "/setpoint/set";
    mqttClient.subscribe(setpointTopic.c_str());
    
    // Подписка на управление реле датчиков
    String sensorsRelayTopic = mqttSettings.prefix + "/sensors/reset";
    mqttClient.subscribe(sensorsRelayTopic.c_str());
    
    // Подписка на запуск розжига
    String ignitionStartTopic = mqttSettings.prefix + "/ignition/start";
    mqttClient.subscribe(ignitionStartTopic.c_str());
    
    // Подписка на вкл/выкл системы
    String systemSetTopic = mqttSettings.prefix + "/system/set";
    mqttClient.subscribe(systemSetTopic.c_str());
    String systemSetTopicAlt = mqttSettings.prefix + "/simple/enabled/set";
    mqttClient.subscribe(systemSetTopicAlt.c_str());

    String circuit1SetTopic = mqttSettings.prefix + "/circuit1/set";
    mqttClient.subscribe(circuit1SetTopic.c_str());
    String circuit2SetTopic = mqttSettings.prefix + "/circuit2/set";
    mqttClient.subscribe(circuit2SetTopic.c_str());
    
    // Подписка на температуру в доме от ESP01
    mqttClient.subscribe("home/esp01/temperature");
    
    // Подписка на LWT статус датчика температуры дома
    mqttClient.subscribe("home/esp01/status");
    
    // Актуальный статус системы (retain) — после callback-цикла тоже продублируем флагом
    queueSystemEnabledMqtt();
    publishSystemEnabledMqtt();
    
    // Проверка режима работы после подключения к MQTT
    // Если режим Комфорт, но датчик температуры дома недоступен, переключаемся на Авто
    if (workMode == 1 && !homeTempSensorLWTOnline) {
      KLog.println("[MQTT] Work mode is Comfort, but home temp sensor is offline. Switching to Auto mode.");
      workMode = 0;
      comfortState = "WAIT";
      comfortStateStartTime = 0;
      saveWorkModeToEEPROM();
    }
    
    return true;
  } else {
    return false;
  }
}

void writeTemperatures(JsonDocument& doc) {
  const uint32_t now = millis();
  const bool available = supplyAvailable();
  doc["supplyTempValid"] = available;
  if (available) doc["supplyTemp"] = supplyTemp;
  else doc["supplyTemp"] = nullptr;
  if (returnFilter.fresh(now)) doc["returnTemp"] = returnTemp;
  else doc["returnTemp"] = nullptr;
  if (boilerFilter.fresh(now)) doc["boilerTemp"] = boilerTemp;
  else doc["boilerTemp"] = nullptr;
  if (outsideFilter.fresh(now)) doc["outdoorTemp"] = outdoorTemp;
  else doc["outdoorTemp"] = nullptr;
}

void publishMqttState() {
  if (!mqttSettings.enabled || !mqttClient.connected()) {
    return;
  }
  
  // Полный JSON со всеми данными
  DynamicJsonDocument doc(2048);
  writeTemperatures(doc);
  doc["homeTemp"] = homeTemp;  // Температура в доме (от ESP01)
  doc["setpoint"] = setpoint;
  doc["fan"] = fanState;
  doc["pump"] = pumpState;
  doc["pump2"] = pump2State;
  doc["frostProtection"] = outdoorForcesPumps();
  doc["circuit1Enabled"] = circuit1Enabled || outdoorForcesPumps();
  doc["circuit2Enabled"] = circuit2Enabled || outdoorForcesPumps();
  doc["systemEnabled"] = systemEnabled;
  doc["pumpCoastActive"] = pumpCoastActive;
  doc["stopReason"] = systemEnabled ? "" : stopReason;
  doc["state"] = supplyGuard.fault ? "SENSOR_FAULT" : systemState;
  doc["wifiRSSI"] = WiFi.RSSI();
  doc["wifiSSID"] = WiFi.SSID();
  doc["wifiIP"] = WiFi.localIP().toString();
  doc["firmwareVersion"] = FIRMWARE_VERSION;
  doc["wifiMAC"] = WiFi.macAddress();
  doc["uptime"] = millis() / 1000;
  doc["freeMem"] = ESP.getFreeHeap();
  // Epoch для Alice/HA: отказываться от показаний если ts устарел (>2–3 мин).
  unsigned long epochTs = 0;
  if (ntpSettings.enabled && timeClient.isTimeSet()) {
    epochTs = timeClient.getEpochTime();
  }
  doc["ts"] = epochTs;
  doc["online"] = 1;

  String json;
  serializeJson(doc, json);
  
  String topic = mqttSettings.prefix + "/state";
  mqttClient.publish(topic.c_str(), json.c_str(), false);  // false = не ждать подтверждения

  // Периодический refresh LWT-топика: при зависании без RST LWT не сработает сразу,
  // но потребители смогут считать status/online устаревшими по max-age.
  String statusTopic = mqttSettings.prefix + "/status";
  mqttClient.publish(statusTopic.c_str(), "online", true);
  String onlineTopic = mqttSettings.prefix + "/online";
  mqttClient.publish(onlineTopic.c_str(), "1", true);
}

void publishMqttSimple() {
  if (!mqttSettings.enabled || !mqttClient.connected()) {
    return;
  }
  
  // Простые публикации (неблокирующие, без подтверждения)
  String tempTopic = mqttSettings.prefix + "/simple/temp";
  String returnTempTopic = mqttSettings.prefix + "/simple/returnTemp";
  String boilerTempTopic = mqttSettings.prefix + "/simple/boilerTemp";
  String outdoorTempTopic = mqttSettings.prefix + "/simple/outdoorTemp";
  String homeTempTopic = mqttSettings.prefix + "/simple/homeTemp";
  String enabledTopic = mqttSettings.prefix + "/simple/enabled";
  String setpointTopic = mqttSettings.prefix + "/simple/setpoint";
  String workModeTopic = mqttSettings.prefix + "/simple/workMode";
  String targetHomeTempTopic = mqttSettings.prefix + "/simple/targetHomeTemp";
  String ipTopic = mqttSettings.prefix + "/simple/ip";
  
  // Публикация температур датчиков
  const bool available = supplyAvailable();
  mqttClient.publish((tempTopic + "Available").c_str(), available ? "1" : "0", true);
  if (available) {
    mqttClient.publish(tempTopic.c_str(), String(supplyTemp, 1).c_str(), false);
  }
  if (returnFilter.fresh(millis()) && returnTemp > 0) {
    mqttClient.publish(returnTempTopic.c_str(), String(returnTemp, 1).c_str(), false);
  }
  if (boilerFilter.fresh(millis()) && boilerTemp > 0) {
    mqttClient.publish(boilerTempTopic.c_str(), String(boilerTemp, 1).c_str(), false);
  }
  if (outsideFilter.fresh(millis()) && outdoorTemp > -50.0 && outdoorTemp < 150.0) {  // Валидный диапазон для уличной температуры
    mqttClient.publish(outdoorTempTopic.c_str(), String(outdoorTemp, 1).c_str(), false);
  }
  if (homeTemp > 0 && homeTemp < 50.0) {  // Валидный диапазон для домашней температуры
    mqttClient.publish(homeTempTopic.c_str(), String(homeTemp, 1).c_str(), false);
  }
  
  // Публикация состояния системы (retain — чтобы wqtt не откатывал переключатель)
  mqttClient.publish(enabledTopic.c_str(), systemEnabled ? "1" : "0", true);
  mqttClient.publish(setpointTopic.c_str(), String(setpoint, 1).c_str(), false);

  String pumpTopic = mqttSettings.prefix + "/simple/pump";
  String pump2Topic = mqttSettings.prefix + "/simple/pump2";
  String fanTopic = mqttSettings.prefix + "/simple/fan";
  String circuit1Topic = mqttSettings.prefix + "/simple/circuit1";
  String circuit2Topic = mqttSettings.prefix + "/simple/circuit2";
  mqttClient.publish(fanTopic.c_str(), fanState ? "1" : "0", false);
  mqttClient.publish(pumpTopic.c_str(), pumpState ? "1" : "0", false);
  mqttClient.publish(pump2Topic.c_str(), pump2State ? "1" : "0", false);
  mqttClient.publish(circuit1Topic.c_str(), (circuit1Enabled || outdoorForcesPumps()) ? "1" : "0", true);
  mqttClient.publish(circuit2Topic.c_str(), (circuit2Enabled || outdoorForcesPumps()) ? "1" : "0", true);
  
  // Публикация режима работы (0 = Авто, 1 = Комфорт)
  mqttClient.publish(workModeTopic.c_str(), String(workMode).c_str(), false);
  
  // Публикация уставки температуры дома
  mqttClient.publish(targetHomeTempTopic.c_str(), String(comfortSettings.targetHomeTemp, 1).c_str(), false);
  
  // Публикация IP адреса (с retain для сохранения последнего значения)
  if (WiFi.status() == WL_CONNECTED) {
    mqttClient.publish(ipTopic.c_str(), WiFi.localIP().toString().c_str(), true);  // true = retain
  }
}

// Публикация детального JSON для обучения ML модели
void publishMqttML() {
  if (!mlSettings.enabled || !mqttSettings.enabled || !mqttClient.connected()) {
    return;
  }
  
  // Минимальные вычисления - только разница температур (простое вычитание)
  float tempDiff = supplyTemp - returnTemp;
  
  // Получение времени от NTP если доступно
  unsigned long currentTime = 0;
  if (ntpSettings.enabled && WiFi.isConnected()) {
    currentTime = timeClient.getEpochTime();
  }
  
  // Детальный JSON для обучения модели
  DynamicJsonDocument doc(3072);  // Увеличенный размер для всех данных
  
  // 1. Температуры
  writeTemperatures(doc);
  doc["homeTemp"] = homeTemp;  // Температура в доме (от ESP01)
  if (supplyAvailable() && returnFilter.fresh(millis())) doc["tempDiff"] = tempDiff;
  else doc["tempDiff"] = nullptr;  // Единственное вычисление - разница температур
  
  // 2. Состояния устройств
  doc["fan"] = fanState;
  doc["pump"] = pumpState;
  doc["pump2"] = pump2State;
  doc["frostProtection"] = outdoorForcesPumps();
  doc["circuit1Enabled"] = circuit1Enabled || outdoorForcesPumps();
  doc["circuit2Enabled"] = circuit2Enabled || outdoorForcesPumps();
  doc["systemEnabled"] = systemEnabled;
  doc["state"] = supplyGuard.fault ? "SENSOR_FAULT" : systemState;
  
  // 2.1. Режим работы
  doc["workMode"] = workMode;  // 0 = Авто, 1 = Комфорт
  doc["workModeName"] = (workMode == 0) ? "Авто" : "Комфорт";
  
  // 2.2. Статус датчика температуры дома
  // Проверяем валидность датчика: LWT online и температура в допустимом диапазоне
  bool homeTempValid = homeTempSensorLWTOnline && homeTemp > 0 && homeTemp < 50.0;
  doc["homeTempSensorValid"] = homeTempValid;
  doc["homeTempSensorLWTOnline"] = homeTempSensorLWTOnline;
  
  // 2.3. Настройки Comfort режима (если активен)
  if (workMode == 1) {
    doc["comfortState"] = comfortState;
    doc["targetHomeTemp"] = comfortSettings.targetHomeTemp;
  } else {
    doc["comfortState"] = "";
    doc["targetHomeTemp"] = 0.0;
  }
  
  // 3. Настройки Auto режима (для контекста)
  doc["setpoint"] = autoSettings.setpoint;
  doc["minTemp"] = autoSettings.minTemp;
  doc["maxTemp"] = autoSettings.maxTemp;
  doc["hysteresis"] = autoSettings.hysteresis;
  doc["inertiaTemp"] = autoSettings.inertiaTemp;
  doc["inertiaTime"] = autoSettings.inertiaTime;
  doc["overheatTemp"] = autoSettings.overheatTemp;
  doc["heatingTimeout"] = autoSettings.heatingTimeout;
  doc["ignitionCold"] = autoSettings.ignitionCold;
  doc["ignitionWarm"] = autoSettings.ignitionWarm;
  doc["extinguishMinutes"] = autoSettings.extinguishMinutes;
  doc["coalMinutes"] = autoSettings.coalMinutes;
  
  // 4. Подброс угля
  doc["coalFeedingActive"] = coalFeedingActive;
  if (coalFeedingActive) {
    doc["coalFeedingElapsed"] = (millis() - coalFeedingStartTime) / 1000;  // секунды
  } else {
    doc["coalFeedingElapsed"] = 0;
  }
  
  // 5. Временные метки
  doc["timestamp"] = currentTime;
  doc["uptime"] = millis() / 1000;
  if (ntpSettings.enabled && WiFi.isConnected()) {
    doc["time"] = getFormattedTime();
    doc["date"] = getFormattedDate();
  } else {
    doc["time"] = "";
    doc["date"] = "";
  }
  
  // 6. WiFi и сеть
  doc["wifiRSSI"] = WiFi.RSSI();
  doc["wifiSSID"] = WiFi.SSID();
  doc["wifiIP"] = WiFi.localIP().toString();
  
  // 7. Системные параметры
  doc["freeMem"] = ESP.getFreeHeap();
  doc["heapSize"] = ESP.getHeapSize();
  
  // 8. ML настройки (интервал публикации)
  doc["mlPublishInterval"] = mlSettings.publishInterval;
  
  // 9. Дополнительная информация
  doc["sensorCount"] = sensors1.getDeviceCount() + sensors2.getDeviceCount();  // Количество найденных датчиков на обеих шинах
  doc["sensorCountBus1"] = sensors1.getDeviceCount();  // Количество на шине 1
  doc["sensorCountBus2"] = sensors2.getDeviceCount();  // Количество на шине 2
  doc["mqttConnected"] = mqttClient.connected();
  
  String json;
  serializeJson(doc, json);
  
  String topic = mqttSettings.prefix + "/ml/data";
  mqttClient.publish(topic.c_str(), json.c_str(), false);  // false = не ждать подтверждения
}

// Обработка поворота энкодера для изменения уставки
void handleEncoderRotation() {
  portENTER_CRITICAL(&encoderMux);
  int delta = encoderLocked ? 0 : encoderPosition;
  encoderPosition = 0;
  portEXIT_CRITICAL(&encoderMux);
  if (delta != 0) {
    const int normalizedDelta = delta; // ISR already caps the pending detents at +/-16.
    // Изменяем уставку с учетом нормализованной дельты (шаг 0.5 градуса на один клик)
    float newSetpoint = setpoint + (normalizedDelta * 0.5);
    
    // Ограничение диапазона
    if (newSetpoint < 40) newSetpoint = 40;
    if (newSetpoint > 80) newSetpoint = 80;
    
    setpoint = newSetpoint;
    autoSettings.setpoint = newSetpoint;
    
    // Отложенное сохранение в EEPROM (не блокируем сразу)
    autoSettingsDirty = true;
    lastAutoSettingsChange = millis();
    
    // Coalesce network writes until the user finishes rotating.
    setpointMqttPending = true;
    lastEncoderRotation = millis();
    updateDisplay();
    char det[50];
    snprintf(det, sizeof(det), "ENC set=%.1fC", setpoint);
    logEvent("SETPOINT", det);
    
  }
}

// Обработка кнопки энкодера - подброс угля (переключатель)
void handleEncoderButton() {
  const unsigned long currentTime = millis();
  const bool raw = digitalRead(PIN_ENCODER_SW) == LOW;
  static bool previousRaw = false, stable = false, armed = false;
  static unsigned long rawChangedAt = 0, generation = 0;
  static unsigned long buttonPressStartTime = 0;
  static bool buttonWasPressed = false, buttonHandled = false, longPressHandled = false;
  static bool cancelled = false;
  if (encoderLocked || generation != encoderResetGeneration) {
    generation = encoderResetGeneration;
    previousRaw = raw; stable = raw; rawChangedAt = currentTime;
    armed = false; buttonWasPressed = false; cancelled = true;
    return;
  }
  if (raw != previousRaw) { previousRaw = raw; rawChangedAt = currentTime; }
  if (currentTime - rawChangedAt < 25) return;
  stable = raw;
  if (!armed) {
    if (!stable) armed = true;
    return;
  }
  unsigned long activity;
  portENTER_CRITICAL(&encoderMux);
  activity = encoderActivity;
  portEXIT_CRITICAL(&encoderMux);
  bool rotationQuiet = currentTime - activity >= 150;
  if (buttonWasPressed && !rotationQuiet) cancelled = true;
  bool currentButtonState = stable;
  const unsigned long BUTTON_MIN_PRESS_MS = 80;
  const unsigned long BUTTON_MIN_INTERVAL_MS = 250;
  const unsigned long BUTTON_LONG_PRESS_MS = 3000;

  // Обработка нажатия кнопки
  if (currentButtonState) {
    // Кнопка нажата
    if (!buttonWasPressed) {
      // Кнопка только что нажата - запоминаем время
      cancelled = !rotationQuiet;
      buttonPressStartTime = rawChangedAt;
      buttonWasPressed = true;
      buttonHandled = false;
      longPressHandled = false;
    } else {
      // Кнопка удерживается - проверяем длительное нажатие
      unsigned long pressDuration = currentTime - buttonPressStartTime;
      if (pressDuration >= BUTTON_LONG_PRESS_MS && !longPressHandled && !cancelled && rotationQuiet) {
        // Длительное нажатие (3 секунды) - явный запуск розжига
        longPressHandled = true;
        if (systemState == "COAL_BURNED" || systemState == "HEATING_TIMEOUT") {
          clearSoftStopFaults("encoder_long");
          boilerExtinguished = true;  // чтобы startIgnition() сработал после сброса soft-stop
        }
        startIgnition();
        if (!systemEnabled && ignitionInProgress) {
          systemEnabled = true;
          saveSystemEnabledToEEPROM();
          queueSystemEnabledMqtt();
        }
        logEvent("ENCODER", "long ignition");
        KLog.println("[ENCODER] Long press detected - starting ignition");
      }
    }
  } 
  else {
    // Кнопка отпущена
    if (buttonWasPressed) {
      // Кнопка только что отпущена
      unsigned long pressDuration = rawChangedAt - buttonPressStartTime;
      
      // Проверяем минимальное время нажатия (защита от дребезга)
      // Короткое нажатие обрабатываем только если не было длительного
      if (!cancelled && rotationQuiet && pressDuration >= BUTTON_MIN_PRESS_MS && 
          pressDuration < BUTTON_LONG_PRESS_MS &&
          !buttonHandled &&
          !longPressHandled &&
          (currentTime - lastButtonPress > BUTTON_MIN_INTERVAL_MS)) {
        
        // Валидное короткое нажатие
        buttonHandled = true;
        lastButtonPress = currentTime;
        
        // Soft-stop / погасание: короткое нажатие = включить систему (сброс latch)
        if (isFaultStopState()) {
          applySystemEnable(true, "encoder");
          logEvent("ENCODER", "short recover");
        }
        // Иначе переключение подброса угля
        else if (!coalFeedingActive) {
          startCoalFeeding();
          logEvent("ENCODER", "coal feed start");
        } else {
          stopCoalFeeding();
          logEvent("ENCODER", "coal feed stop");
        }
      }
      
      buttonWasPressed = false;
      buttonPressStartTime = 0;
    }
  }
}

// Главная функция обработки энкодера
void handleEncoder() {
  handleEncoderRotation(); // Сначала обрабатываем поворот
  handleEncoderButton();   // Затем обрабатываем кнопку
}

// Обработка команд через Serial для отладки энкодера (только при KOTEL_SERIAL_LOG=1)
void handleSerialCommands() {
#if !KOTEL_SERIAL_LOG
  static char line[256];
  static size_t used = 0;
  static bool overflow = false;
  while (Serial.available() > 0) {
    char ch = Serial.read();
    if (ch == '\n') {
      line[used] = '\0';
      if (!overflow && strncmp(line, "WIFI_BACKUP ", 12) == 0) {
        DynamicJsonDocument doc(256);
        if (!deserializeJson(doc, line + 12)) {
          String ssid = doc["ssid"] | "";
          String pass = doc["password"] | "";
          if (ssid.length() && ssid.length() <= 32 && pass.length() >= 8 && pass.length() <= 63) {
            WiFiSettings previous = wifiSettings;
            wifiSettings.backupSSID = ssid;
            wifiSettings.backupPassword = pass;
            wifiSettings.useBackup = true;
            saveWiFiSettingsToEEPROM();
            if (settingsStoreLastError[0] == '\0') {
              Serial.println("[WiFi] backup profile saved");
              startWifiAttempt(true);
            } else {
              wifiSettings = previous;
              Serial.println("[WiFi] backup profile save failed");
            }
          }
        }
      }
      memset(line, 0, sizeof(line));
      used = 0;
      overflow = false;
    } else if (ch != '\r') {
      if (used < sizeof(line) - 1) line[used++] = ch;
      else overflow = true;
    }
  }
  return;
#else
  if (Serial.available() > 0) {
    String command = Serial.readStringUntil('\n');
    command.trim();
    command.toLowerCase();
    
    if (command == "1") {
      // Тест: поворот влево (уменьшение)
      KLog.println("[ТЕСТ] Симуляция поворота влево");
      encoderPosition--;
      lastEncoderRotation = millis(); // Сбрасываем время поворота для теста
      KLog.print("[ТЕСТ] encoderPosition = ");
      KLog.println(encoderPosition);
      handleEncoderRotation(); // Обрабатываем изменение
    }
    else if (command == "2") {
      // Тест: поворот вправо (увеличение)
      KLog.println("[ТЕСТ] Симуляция поворота вправо");
      encoderPosition++;
      lastEncoderRotation = millis(); // Сбрасываем время поворота для теста
      KLog.print("[ТЕСТ] encoderPosition = ");
      KLog.println(encoderPosition);
      handleEncoderRotation(); // Обрабатываем изменение
    }
    else if (command == "3") {
      // Тест: нажатие кнопки
      KLog.println("[ТЕСТ] Симуляция нажатия кнопки");
      KLog.print("[ТЕСТ] Текущее состояние подброса: ");
      KLog.println(coalFeedingActive ? "АКТИВЕН" : "ВЫКЛ");
      KLog.println("[ТЕСТ] Переключение подброса угля...");
      if (!coalFeedingActive) {
        startCoalFeeding();
        KLog.println("[ТЕСТ] ✓ Подброс угля АКТИВИРОВАН");
      } else {
        stopCoalFeeding();
        KLog.println("[ТЕСТ] ✓ Подброс угля ОСТАНОВЛЕН");
      }
    }
    else if (command == "s" || command == "status") {
      // Показать статус энкодера
      KLog.println("\n=== СТАТУС ЭНКОДЕРА ===");
      KLog.print("encoderPosition: ");
      KLog.println(encoderPosition);
      KLog.print("lastEncoderPosition: ");
      KLog.println(lastEncoderPosition);
      KLog.print("lastEncoderChange: ");
      KLog.print(millis() - lastEncoderChange);
      KLog.println(" мс назад");
      KLog.print("lastEncoderRotation: ");
      KLog.print(millis() - lastEncoderRotation);
      KLog.println(" мс назад");
      KLog.print("lastEncoderISRTime: ");
      KLog.print(millis() - lastEncoderISRTime);
      KLog.println(" мс назад");
      KLog.print("encoderISRCount (всего прерываний): ");
      KLog.println(encoderISRCount);
      KLog.print("lastEncoderState (бинарный): ");
      KLog.println(lastEncoderState, BIN);
      KLog.print("Уставка: ");
      KLog.print(setpoint, 1);
      KLog.println("°C");
      KLog.print("Состояние кнопки (GPIO ");
      KLog.print(PIN_ENCODER_SW);
      KLog.print("): ");
      bool btnState = digitalRead(PIN_ENCODER_SW);
      KLog.println(btnState == LOW ? "НАЖАТА" : "ОТПУЩЕНА");
      KLog.print("Состояние CLK (GPIO ");
      KLog.print(PIN_ENCODER_CLK);
      KLog.print("): ");
      KLog.println(digitalRead(PIN_ENCODER_CLK));
      KLog.print("Состояние DT (GPIO ");
      KLog.print(PIN_ENCODER_DT);
      KLog.print("): ");
      KLog.println(digitalRead(PIN_ENCODER_DT));
      KLog.print("Подброс угля: ");
      KLog.println(coalFeedingActive ? "АКТИВЕН" : "ВЫКЛ");
      KLog.println("=====================\n");
    }
    else if (command == "h" || command == "help" || command == "?") {
      // Справка
      KLog.println("\n=== КОМАНДЫ ОТЛАДКИ ЭНКОДЕРА ===");
      KLog.println("1 - Тест: поворот влево (уменьшение уставки)");
      KLog.println("2 - Тест: поворот вправо (увеличение уставки)");
      KLog.println("3 - Тест: нажатие кнопки (переключение подброса)");
      KLog.println("s - Показать статус энкодера");
      KLog.println("h - Показать эту справку");
      KLog.println("===============================\n");
    }
    else if (command.length() > 0) {
      KLog.print("[ОШИБКА] Неизвестная команда: ");
      KLog.println(command);
      KLog.println("Введите 'h' для справки");
    }
  }
#endif
}

// --- Actuator layer: единая точка GPIO для FAN / PUMP / PUMP2 ---
// A sensor outage pauses heating without changing the user's system enable flag.
void serviceSupplyGuard(unsigned long now) {
  supplyGuard.tick(now);
  if (supplyGuard.fault && !supplyFaultApplied) {
    supplyFaultApplied = true;
    supplyFaultFanWasOn = fanState;
    supplyFaultStart = now;
    manualFanControl = false;
    setFanDesired(false);
    logEvent("SENSOR_FAULT", "Подача: нет данных >5 мин");
  } else if (!supplyGuard.fault && supplyFaultApplied) {
    supplyFaultApplied = false;
    if (ignitionInProgress) ignitionStartTime += uint32_t(now - supplyFaultStart);
    heatingStartTime = 0;
    lastFanToggleTime = 0;
    supplyHistory = {{0}, 0, 0, 0, false};
    addToHistory(&supplyHistory, supplyTemp);
    logEvent("SENSOR_RESTORED", "Подача стабильна 60 с");
    // Restore demand, never a disabled system, a latched stop or an overheat.
    float limit = workMode == 1 ? comfortSettings.warningTemp : autoSettings.overheatTemp;
    if (supplyFaultFanWasOn && systemEnabled && !coalFeedingActive && !isFaultStopState() &&
        supplyTemp < limit && (ignitionInProgress || supplyTemp < autoSettings.setpoint + autoSettings.hysteresis)) {
      setFanDesired(true);
      heatingStartTime = now;
      heatProgress.begin(supplyTemp);
    }
    supplyFaultFanWasOn = false;
  }
}

void forceOtaOutputs() {
  // OTA overrides manual mode, circuit disables and ignition hold.
  manualFanControl = manualPumpControl = manualPump2Control = false;
  clearIgnitionPumpHold();
  pumpCircuitApplyPending = false;
  pump2StaggerPending = false;
  setFanDesired(false);
  setPumpDesired(true);
  setPump2Desired(true);
  writeActuatorGpios();
}

static unsigned long otaSafeStarted = 0;
void beginOtaSafeMode() {
  if (otaSafeMode) return;
  otaSafeMode = true;
  otaSafeStarted = millis();
  forceOtaOutputs();
  logEvent("OTA_SAFE", "Вент выкл, оба насоса вкл");
}
void endOtaSafeMode() {
  if (!otaSafeMode) return;
  otaSafeMode = false;
  if (ignitionInProgress) ignitionStartTime += uint32_t(millis() - otaSafeStarted);
  heatingStartTime = 0;
  lastFanToggleTime = 0;
  // Resume through the normal control loop, after it checks sensor health.
}
struct OtaSafeSession {
  bool owner;
  OtaSafeSession() : owner(!otaSafeMode) { if (owner) beginOtaSafeMode(); }
  ~OtaSafeSession() { if (owner) endOtaSafeMode(); }
};

void beginFanCycle(unsigned long now) {
  fanStartTime = now;
  maxTempDuringFan = isSupplyTempValid() ? supplyTemp : 0.0f;
  coalBurnedCheckStart = 0;
}

void endFanCycle() {
  fanStartTime = 0;
  maxTempDuringFan = 0.0f;
  coalBurnedCheckStart = 0;
}

void writeActuatorGpios() {
  if (supplyGuard.fault || otaSafeMode) fanState = false;
  int fanLevel = fanState ? HIGH : (relaySettings.fanOffIsLow ? LOW : HIGH);
  digitalWrite(PIN_RELAY_FAN, fanLevel);

  if (!manualPumpControl) {
    int pumpLevel = pumpState ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
    drivePumpPin(PIN_RELAY_PUMP, pumpLevel);
  }
  if (!manualPump2Control) {
    int pump2Level = pump2State ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
    drivePumpPin(PIN_RELAY_PUMP2, pump2Level);
  }
}

void setFanDesired(bool on) {
  if (on && (supplyGuard.fault || otaSafeMode || supplyFilter.pending85)) on = false;
  if (on && isSupplyTempValid() && supplyTemp >= (workMode == 1 ? comfortSettings.warningTemp : autoSettings.overheatTemp)) on = false;
  if (fanState == on) {
    if (on && fanStartTime == 0) {
      beginFanCycle(millis());
    }
    writeActuatorGpios();
    return;
  }
  fanState = on;
  if (on) {
    beginFanCycle(millis());
    logEvent("FAN", "Вентилятор вкл");
  } else {
    endFanCycle();
    logEvent("FAN", "Вентилятор выкл");
  }
  writeActuatorGpios();
}

void setPumpDesired(bool on) {
  if (manualPumpControl) {
    return;
  }
  if (pumpState == on) {
    return;
  }
  pumpState = on;
  int pumpLevel = pumpState ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
  drivePumpPin(PIN_RELAY_PUMP, pumpLevel);
  logEvent("PUMP", on ? "Насос 1 вкл" : "Насос 1 выкл");
}

void setPump2Desired(bool on) {
  if (manualPump2Control) {
    return;
  }
  if (pump2State == on) {
    return;
  }
  pump2State = on;
  int pump2Level = pump2State ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
  drivePumpPin(PIN_RELAY_PUMP2, pump2Level);
  logEvent("PUMP", on ? "Насос 2 вкл" : "Насос 2 выкл");
}

void queuePumpCircuitApply(bool demand, bool forceSafety) {
  pumpCircuitApplyDemand = demand;
  pumpCircuitApplyForceSafety = forceSafety;
  pumpCircuitApplyPending = true;
}

void processPumpStagger(unsigned long now) {
  if (!pump2StaggerPending) {
    return;
  }
  if (int32_t(now - pump2StaggerAtMs) < 0) {
    return;
  }
  pump2StaggerPending = false;
  setPump2Desired(pump2StaggerTargetOn);
}

// Применение спроса насосов с учётом контуров и safety (rise/frost)
void applyPumpCircuitOutputs(bool demand, bool forceSafety) {
  bool c1 = circuit1Enabled;
  bool c2 = circuit2Enabled;
  bool bothOff = !c1 && !c2;

  bool want1 = false;
  bool want2 = false;

  if (outdoorForcesPumps()) {
    // Includes queued commands, ignition and shutdown. Keep the two-second stagger below.
    manualPumpControl = manualPump2Control = false;
    want1 = want2 = true;
  } else if (forceSafety) {
    if (bothOff) {
      want1 = true;
      want2 = true;
    } else {
      want1 = c1;
      want2 = c2;
    }
  } else if (bothOff) {
    want1 = false;
    want2 = false;
  } else {
    want1 = demand && c1;
    want2 = demand && c2;
  }

  unsigned long now = millis();
  bool was1 = pumpState;
  bool was2 = pump2State;

  // Выключение — сразу, без пауз
  if (!want1 && !want2) {
    pump2StaggerPending = false;
    setPumpDesired(false);
    setPump2Desired(false);
    return;
  }
  if (!want1) {
    pump2StaggerPending = false;
    setPumpDesired(false);
    setPump2Desired(want2);
    return;
  }
  if (!want2) {
    pump2StaggerPending = false;
    setPumpDesired(want1);
    setPump2Desired(false);
    return;
  }

  // Оба насоса с OFF → ON: сначала контур 1, контур 2 через PUMP2_STAGGER_MS (меньше просадки питания)
  if (want1 && !was1 && want2 && !was2) {
    setPumpDesired(true);
    pump2StaggerPending = true;
    pump2StaggerTargetOn = true;
    pump2StaggerAtMs = now + PUMP2_STAGGER_MS;
    return;
  }

  // Срок уже назначен. Сдвигать его здесь нельзя: updatePumpLogic зовёт это каждый круг,
  // и насос 2 тогда не включается никогда.
  if (pump2StaggerPending && want2 && !was2 && was1) {
    setPumpDesired(want1);
    return;
  }

  pump2StaggerPending = false;
  setPumpDesired(want1);
  setPump2Desired(want2);
}

// Функция синхронизации состояния реле с переменными
void syncRelays() {
  if (otaSafeMode) { forceOtaOutputs(); return; }
  if (supplyGuard.fault && fanState) setFanDesired(false);
  // Проверка таймаута ручного управления (2 минуты)
  if (lastManualControlTime > 0) {
    unsigned long elapsed = millis() - lastManualControlTime;
    if (elapsed > MANUAL_CONTROL_TIMEOUT) {
      if (manualFanControl) {
        manualFanControl = false;
        KLog.println("[Реле] Ручное управление вентилятором отключено (таймаут 2 мин)");
      }
      if (manualPumpControl) {
        manualPumpControl = false;
        KLog.println("[Реле] Ручное управление насосом 1 отключено (таймаут 2 мин)");
      }
      if (manualPump2Control) {
        manualPump2Control = false;
        KLog.println("[Реле] Ручное управление насосом 2 отключено (таймаут 2 мин)");
      }
      lastManualControlTime = 0;
    }
  }

  // Safety: ручной вентилятор не должен работать при перегреве
  if (fanState && isSupplyTempValid()) {
    float ohLimit = (workMode == 1) ? comfortSettings.warningTemp : autoSettings.overheatTemp;
    if (supplyTemp >= ohLimit) {
      KLog.println("[Безопасность] Ручной вентилятор принудительно ВЫКЛ (перегрев)");
      setFanDesired(false);
      manualFanControl = false;
    }
  }

  // Если система выключена: вентилятор всегда OFF; насосы — по pumpState/pump2State
  if (!systemEnabled) {
    if (fanState) {
      setFanDesired(false);
    } else {
      writeActuatorGpios();
    }
    return;
  }

  if (!manualFanControl) {
    writeActuatorGpios();
  } else {
    // Fan под manual — пишем текущий fanState; насосы по логике
    int fanLevel = fanState ? HIGH : (relaySettings.fanOffIsLow ? LOW : HIGH);
    digitalWrite(PIN_RELAY_FAN, fanLevel);
    if (!manualPumpControl) {
      int pumpLevel = pumpState ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
      drivePumpPin(PIN_RELAY_PUMP, pumpLevel);
    }
    if (!manualPump2Control) {
      int pump2Level = pump2State ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
      drivePumpPin(PIN_RELAY_PUMP2, pump2Level);
    }
  }
}

// Функция запуска подброса угля
void startCoalFeeding() {
  if (coalFeedingActive) {
    return;  // Уже активен
  }
  
  coalFeedingActive = true;
  coalFeedingStartTime = millis();
  fanStateBeforeCoalFeeding = fanState;
  
  // Выключаем вентилятор через actuator layer (закрывает fan cycle)
  setFanDesired(false);
  
  
  // Публикация в MQTT
  if (mqttSettings.enabled && mqttClient.connected()) {
    String topic = mqttSettings.prefix + "/coalFeeding";
    mqttClient.publish(topic.c_str(), "1");
  }
  
  updateDisplay();
}

// Функция остановки подброса угля
void stopCoalFeeding() {
  if (!coalFeedingActive) {
    return;  // Не активен
  }
  
  coalFeedingActive = false;
  
  // Восстанавливаем состояние вентилятора (или оставляем выключенным, если система выключена)
  if (!systemEnabled) {
    setFanDesired(false);
  }
  // иначе оставляем управление автоматике (fan остаётся OFF после подброса)
  
  // Публикация в MQTT
  if (mqttSettings.enabled && mqttClient.connected()) {
    String topic = mqttSettings.prefix + "/coalFeeding";
    mqttClient.publish(topic.c_str(), "0");
  }
  
  updateDisplay();
}

// Функция проверки и автоматического завершения подброса угля (резерв на случай забытого включения)
void checkCoalFeeding() {
  if (!coalFeedingActive) {
    return;
  }
  
  unsigned long elapsed = millis() - coalFeedingStartTime;
  
  // Автоматическое завершение через 30 минут (резерв, если забыли выключить)
  if (elapsed >= (30 * 60 * 1000)) {
    stopCoalFeeding();
  }
}

// Получение времени работы подброса угля в секундах (с момента начала)
int getCoalFeedingRemainingSeconds() {
  if (!coalFeedingActive) {
    return 0;
  }
  
  unsigned long elapsed = millis() - coalFeedingStartTime;
  unsigned long remaining = COAL_FEEDING_DURATION - elapsed;
  
  if (remaining > COAL_FEEDING_DURATION) {
    // Защита от переполнения (если elapsed больше длительности)
    return 0;
  }
  
  return (int)(remaining / 1000);  // Возвращаем оставшиеся секунды
}

// Проверка валидности датчика температуры дома
bool isHomeTempSensorValid(unsigned long now) {
  // Сначала проверяем LWT статус - если offline, датчик невалиден
  if (!homeTempSensorLWTOnline) {
    return false;
  }
  
  // Если LWT online, разрешаем режим комфорт, даже если температура еще не получена
  // Это позволяет включить режим комфорт сразу после появления датчика в сети
  // Проверку температуры и таймаута используем только как дополнительную информацию
  
  return true;
}

// Функция управления режимом "Комфорт"
void handleComfortMode(unsigned long now) {
  // Проверка наличия температуры в доме - если датчик offline, переключаемся на режим Авто
  if (!isHomeTempSensorValid(now)) {
    KLog.println("[Comfort] Home temperature sensor offline, switching to Auto mode");
    workMode = 0;
    saveWorkModeToEEPROM();
    comfortState = "WAIT";
    comfortStateStartTime = 0;
    homeTempAtStateStart = 0.0;
    return;
  }
  
  // Вычисляем промежуточную температуру
  float intermediateTemp = (comfortSettings.minBoilerTemp + comfortSettings.maxBoilerTemp) / 2.0;
  
  // Адаптивная температура поддержания
  float maintainTemp = comfortSettings.minBoilerTemp + 5.0;
  if (homeTemp < comfortSettings.targetHomeTemp) {
    maintainTemp = comfortSettings.minBoilerTemp + 3.0;
  } else {
    maintainTemp = comfortSettings.minBoilerTemp + 7.0;
  }
  
  // Защита от перегрева
  if (supplyTemp >= comfortSettings.warningTemp) {
    setFanDesired(false);
    systemState = "OVERHEAT";
    comfortState = "OVERHEAT";
    return;
  }
  
  // Восстановление после перегрева
  if (comfortState == "OVERHEAT" && supplyTemp < comfortSettings.warningTemp) {
    comfortState = "WAIT";
    comfortStateStartTime = now;
    systemState = "Ожидание";
    KLog.println("[Comfort] Восстановление после перегрева");
  }
  
  unsigned long stateElapsed = (comfortStateStartTime == 0) ? 0 : 
    ((now >= comfortStateStartTime) ? (now - comfortStateStartTime) : (ULONG_MAX - comfortStateStartTime + now)) / 60000;
  
  if (comfortState == "WAIT") {
    systemState = "Ожидание";
    setFanDesired(false);
    if (homeTemp < (comfortSettings.targetHomeTemp - comfortSettings.hysteresisOn)) {
      comfortState = "HEATING_1";
      comfortStateStartTime = now;
      homeTempAtStateStart = homeTemp;
    }
  } else if (comfortState == "HEATING_1") {
    systemState = "Разогрев 1";
    if (supplyTemp < intermediateTemp) {
      if (!boilerExtinguished) {
        setFanDesired(true);
      }
    } else {
      setFanDesired(false);
      comfortState = "WAIT_COOLING";
      comfortStateStartTime = now;
      homeTempAtStateStart = homeTemp;
    }
  } else if (comfortState == "WAIT_COOLING") {
    systemState = "Ожидание охлаждения";
    if (supplyTemp < 63.0) {
      setFanDesired(true);
    } else if (supplyTemp >= comfortSettings.waitTemp) {
      setFanDesired(false);
    }
    if (stateElapsed >= comfortSettings.waitCoolingTime) {
      if (supplyTemp <= comfortSettings.waitTemp && supplyTemp >= 60.0) {
        comfortState = "WAIT_HEATING";
        comfortStateStartTime = now;
        homeTempAtStateStart = homeTemp;
      } else if (supplyTemp < 55.0) {
        comfortState = "HEATING_1";
        comfortStateStartTime = now;
      }
    }
  } else if (comfortState == "WAIT_HEATING") {
    systemState = "Ожидание прогрева";
    if (supplyTemp < 63.0) {
      setFanDesired(true);
    } else if (supplyTemp >= comfortSettings.waitTemp) {
      setFanDesired(false);
    }
    if (stateElapsed >= comfortSettings.waitAfterHeating1Time) {
      float homeTempChange = homeTemp - homeTempAtStateStart;
      if (homeTempChange >= 0.5 || homeTemp >= comfortSettings.catchUpTemp) {
        comfortState = "COMFORT";
        comfortStateStartTime = now;
        homeTempAtStateStart = homeTemp;
      } else {
        comfortState = "HEATING_2";
        comfortStateStartTime = now;
        homeTempAtStateStart = homeTemp;
      }
    }
  } else if (comfortState == "HEATING_2") {
    systemState = "Разогрев 2";
    if (supplyTemp < comfortSettings.maxBoilerTemp) {
      setFanDesired(true);
    } else {
      setFanDesired(false);
      comfortState = "WAIT_HEATING";
      comfortStateStartTime = now;
      homeTempAtStateStart = homeTemp;
    }
  } else if (comfortState == "COMFORT") {
    systemState = "Комфорт";
    // Проверяем, достигли ли целевой температуры - если да, выключаем вентилятор и переходим в MAINTAIN
    if (homeTemp >= comfortSettings.targetHomeTemp) {
      setFanDesired(false);
      comfortState = "MAINTAIN";
      comfortStateStartTime = now;
      homeTempAtStateStart = homeTemp;
    } else {
      float comfortLow = intermediateTemp - comfortSettings.hysteresisBoiler;
      float comfortHigh = intermediateTemp + comfortSettings.hysteresisBoiler;
      if (supplyTemp < comfortLow) {
        setFanDesired(true);
      } else if (supplyTemp >= comfortHigh) {
        setFanDesired(false);
      }
      if (stateElapsed > 0 && stateElapsed % comfortSettings.inertiaCheckInterval == 0) {
        float homeTempChange = homeTemp - homeTempAtStateStart;
        if (homeTemp < 23.0) {
          comfortState = "HEATING_1";
          comfortStateStartTime = now;
          homeTempAtStateStart = homeTemp;
        } else if (stateElapsed >= comfortSettings.waitAfterReductionTime && homeTempChange < 0.3) {
          comfortState = "HEATING_2";
          comfortStateStartTime = now;
          homeTempAtStateStart = homeTemp;
        }
      }
    }
  } else if (comfortState == "MAINTAIN") {
    systemState = "Поддержание";
    // Если температура дома уже выше целевой с гистерезисом выключения, выключаем вентилятор
    if (homeTemp >= (comfortSettings.targetHomeTemp + comfortSettings.hysteresisOff)) {
      setFanDesired(false);
    } else if (homeTemp < (comfortSettings.targetHomeTemp - comfortSettings.hysteresisOn)) {
      // Если температура упала ниже целевой, начинаем нагрев
      comfortState = "HEATING_1";
      comfortStateStartTime = now;
      homeTempAtStateStart = homeTemp;
      setFanDesired(true);
    } else {
      // Поддержание температуры котла в диапазоне
      float maintainLow = maintainTemp - comfortSettings.hysteresisBoiler;
      float maintainHigh = maintainTemp + comfortSettings.hysteresisBoiler;
      if (supplyTemp < maintainLow) {
        setFanDesired(true);
      } else if (supplyTemp >= maintainHigh) {
        setFanDesired(false);
      }
    }
  }
  
  // Проверка погасания котла в режиме Комфорт (только если не в режиме розжига)
  if (!ignitionInProgress && !boilerExtinguished && fanState) {
    checkBoilerExtinguished(now);
    // Если котел погас, переключаемся в режим Авто
    if (boilerExtinguished) {
      workMode = 0;
      saveWorkModeToEEPROM();
      comfortState = "WAIT";
      comfortStateStartTime = 0;
      homeTempAtStateStart = 0.0;
    }
  }
}

// Загрузка index.html / index.html.gz в SPIFFS (восстановление UI без полного SPIFFS OTA)
static File spiffsUploadFile;
static String spiffsUploadPath;
void handleSpiffsIndexUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    String name = upload.filename;
    name.toLowerCase();
    spiffsUploadPath = name.endsWith(".gz") ? "/index.html.gz" : "/index.html";
    // Не оставлять устаревший twin: иначе gzip предпочтут старому UI
    if (spiffsUploadPath.endsWith(".gz")) {
      SPIFFS.remove("/index.html");
    } else {
      SPIFFS.remove("/index.html.gz");
    }
    SPIFFS.remove(spiffsUploadPath);
    spiffsUploadFile = SPIFFS.open(spiffsUploadPath, "w");
    KLog.print("[FS] Upload start: ");
    KLog.println(spiffsUploadPath);
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (spiffsUploadFile) {
      spiffsUploadFile.write(upload.buf, upload.currentSize);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (spiffsUploadFile) {
      spiffsUploadFile.close();
    }
    KLog.print("[FS] Upload end bytes=");
    KLog.println(upload.totalSize);
  }
}

// Отдача файла кусками с yield/WDT — streamFile(224KB) блокировал loop и ронял ESP
static bool streamFileChunked(File& file, const char* contentType, bool gzip) {
  size_t total = file.size();
  if (total == 0) {
    return false;
  }
  server.sendHeader("Cache-Control", "no-cache, must-revalidate");
  server.sendHeader("Connection", "close");
  if (gzip) {
    server.sendHeader("Content-Encoding", "gzip");
  }
  server.setContentLength(total);
  server.send(200, contentType, "");

  WiFiClient client = server.client();
  uint8_t buf[512];
  size_t sent = 0;
  while (sent < total && client.connected()) {
    size_t want = total - sent;
    if (want > sizeof(buf)) {
      want = sizeof(buf);
    }
    int n = file.read(buf, want);
    if (n <= 0) {
      break;
    }
    size_t off = 0;
    while (off < (size_t)n && client.connected()) {
      size_t w = client.write(buf + off, n - off);
      if (w == 0) {
        delay(1);
        yield();
        esp_task_wdt_reset();
        continue;
      }
      off += w;
    }
    sent += off;
    yield();
    esp_task_wdt_reset();
  }
  return sent == total;
}

void publishCircuitsMqtt() {
  if (!mqttSettings.enabled || !mqttClient.connected()) {
    circuitsMqttPending = false;
    return;
  }
  String t1 = mqttSettings.prefix + "/simple/circuit1";
  String t2 = mqttSettings.prefix + "/simple/circuit2";
  String p1 = mqttSettings.prefix + "/simple/pump";
  String p2 = mqttSettings.prefix + "/simple/pump2";
  mqttClient.publish(t1.c_str(), (circuit1Enabled || outdoorForcesPumps()) ? "1" : "0", true);
  mqttClient.publish(t2.c_str(), (circuit2Enabled || outdoorForcesPumps()) ? "1" : "0", true);
  mqttClient.publish(p1.c_str(), pumpState ? "1" : "0", false);
  mqttClient.publish(p2.c_str(), pump2State ? "1" : "0", false);
  circuitsMqttPending = false;
}

// Web UI travels with firmware; keep SPIFFS settings, history and logs intact.
#include "WebUi.h"
void handleWebInterface() {
  server.sendHeader("Cache-Control", "no-cache, must-revalidate");
  server.sendHeader("Connection", "close");
  server.sendHeader("Content-Encoding", "gzip");
  server.setContentLength(sizeof(WEB_UI_GZIP));
  server.send(200, "text/html; charset=utf-8", "");
  WiFiClient client = server.client();
  size_t offset = 0;
  unsigned long lastProgress = millis();
  while (offset < sizeof(WEB_UI_GZIP) && client.connected()) {
    size_t count = sizeof(WEB_UI_GZIP) - offset;
    if (count > 1024) count = 1024;
    handleEncoder();
    size_t written = client.write(WEB_UI_GZIP + offset, count);
    if (written) { offset += written; lastProgress = millis(); }
    else if (millis() - lastProgress > 2000) { client.stop(); break; }
    delay(1);
    esp_task_wdt_reset();
  }
}

void handleStatus() {
  DynamicJsonDocument doc(3072);
  doc["encoderLocked"] = encoderLocked;
  writeTemperatures(doc);
  doc["hysteresis"] = autoSettings.hysteresis;
  doc["homeTemp"] = homeTemp;  // Температура в доме (от ESP01)
  doc["setpoint"] = setpoint;
  // Settings can be applied to the running controller while NVS retries a write.
  doc["setpointPersisted"] = !autoSettingsDirty;
  doc["fan"] = fanState;
  doc["pump"] = pumpState;
  doc["pump2"] = pump2State;
  doc["frostProtection"] = outdoorForcesPumps();
  doc["circuit1Enabled"] = circuit1Enabled || outdoorForcesPumps();
  doc["circuit2Enabled"] = circuit2Enabled || outdoorForcesPumps();
  doc["systemEnabled"] = systemEnabled;
  doc["state"] = supplyGuard.fault ? "SENSOR_FAULT" : systemState;
  doc["workMode"] = workMode;
  doc["workModeName"] = (workMode == 0) ? "Авто" : "Комфорт";
  doc["homeTempSensorValid"] = isHomeTempSensorValid(millis());  // Статус датчика температуры дома
  doc["homeTempSensorLWTOnline"] = homeTempSensorLWTOnline;  // LWT статус датчика (online/offline)
  doc["sensorsRestarting"] = !sensorsRelayState || supplyFilter.pending85 || supplyFilter.recheck;
  const uint32_t displayNow = millis();
  auto addHeld = [&](const char* key, const TemperatureFilter& channel) {
    if (channel.held(displayNow)) doc["previous"][key] = channel.displayed;
  };
  if (!supplyGuard.fault && systemState != "OVERHEAT" && comfortState != "OVERHEAT")
    addHeld("supplyTemp", supplyFilter);
  addHeld("returnTemp", returnFilter);
  addHeld("boilerTemp", boilerFilter);
  addHeld("outdoorTemp", outsideFilter);
  doc["supplyConfigured"] = sensorMapping.supply.length() == 16;
  doc["overheatTemp"] = workMode == 1 ? comfortSettings.warningTemp : autoSettings.overheatTemp;
  doc["supplySensorFault"] = supplyGuard.fault;
  doc["supplyRecoveryStable"] = supplyGuard.stabilizing;
  doc["supplyLastGoodAgeMs"] = uint32_t(millis() - supplyGuard.lastGood);
  doc["otaSafeMode"] = otaSafeMode;
  doc["settingsStoreError"] = settingsStoreError;
  doc["journalRecovered"] = eventStore.recovered;
  doc["journalSaved"] = eventStore.hasSnapshot();
  doc["journalSaveError"] = eventLogSaveError;
  doc["journalDirty"] = eventLogDirty;
  if (autoSettingsSaveFailed) doc["settingsSaveError"] = settingsStoreLastError;
  doc["settingsMigrationRejected"] = settingsMigrationRejected;
  if (workMode == 1) {
    doc["comfortState"] = comfortState;
    doc["targetHomeTemp"] = comfortSettings.targetHomeTemp;  // Уставка для дома в режиме Комфорт
  }
  doc["firmwareVersion"] = FIRMWARE_VERSION;
  {
    // Автоочистка успешного баннера через ~45 мин после загрузки
    if (otaResult.status == OTA_RES_SUCCESS && millis() > OTA_SUCCESS_AUTO_CLEAR_MS) {
      clearOtaResult();
    }
    JsonObject ur = doc.createNestedObject("updateResult");
    ur["status"] = (otaResult.status == OTA_RES_SUCCESS) ? "success"
                 : (otaResult.status == OTA_RES_FAIL) ? "fail"
                 : (otaResult.status == OTA_RES_PENDING) ? "pending" : "none";
    ur["fromVersion"] = otaResult.fromVersion;
    ur["toVersion"] = otaResult.toVersion;
    ur["message"] = otaResult.message;
    ur["hasError"] = (otaResult.status == OTA_RES_FAIL);
    ur["hasSuccess"] = (otaResult.status == OTA_RES_SUCCESS);
  }
  doc["wifiStatus"] = WiFi.status() == WL_CONNECTED ? "Подключен" : "Отключен";
  doc["wifiRSSI"] = WiFi.RSSI();
  doc["mqttStatus"] = (mqttSettings.enabled && mqttClient.connected()) ? "Подключен" : (mqttSettings.enabled ? "Отключен" : "Выключен");
  doc["coalFeeding"] = coalFeedingActive;
  doc["coalFeedingRemaining"] = getCoalFeedingRemainingSeconds();
  doc["pumpCoastActive"] = pumpCoastActive;
  
  // Предупреждение о низкой температуре обратки
  bool lowReturnTemp = (pumpState && returnFilter.fresh(millis()) && returnTemp > 0 && returnTemp < 40.0);
  doc["lowReturnTemp"] = lowReturnTemp;
  
  // Предупреждение о прогорании угля
  bool coalBurned = (systemState == "COAL_BURNED");
  doc["coalBurned"] = coalBurned;
  
  // Информация о погасании котла и розжиге
  doc["boilerExtinguished"] = boilerExtinguished;
  doc["ignitionInProgress"] = ignitionInProgress;
  if (ignitionInProgress) {
      unsigned long ignitionElapsed = (millis() >= ignitionStartTime) ? (millis() - ignitionStartTime) : (ULONG_MAX - ignitionStartTime + millis());
    doc["ignitionElapsed"] = ignitionElapsed / 1000;  // секунды
    doc["ignitionStartTemp"] = ignitionStartTemp;
    doc["ignitionTempIncrease"] = supplyTemp - ignitionStartTemp;
  }
  
  // Статистика работы вентилятора
  doc["fanStats"] = JsonObject();
  doc["fanStats"]["totalWorkTime"] = fanStats.totalWorkTime / 1000;  // секунды
  doc["fanStats"]["dailyWorkTime"] = fanStats.dailyWorkTime / 1000;  // секунды
  doc["fanStats"]["cycleCount"] = fanStats.cycleCount;
  doc["fanStats"]["dailyCycleCount"] = fanStats.dailyCycleCount;
  if (fanStartTime > 0 && fanState) {
    unsigned long currentWorkTime = (millis() >= fanStartTime) ? (millis() - fanStartTime) : (ULONG_MAX - fanStartTime + millis());
    doc["fanStats"]["currentWorkTime"] = currentWorkTime / 1000;  // секунды
  } else {
    doc["fanStats"]["currentWorkTime"] = 0;
  }
  
  // Диагностическая информация
  doc["freeHeap"] = ESP.getFreeHeap();
  doc["minFreeHeap"] = ESP.getMinFreeHeap();
  doc["cpuLoad"] = round(cpuLoad * 10) / 10.0;
  doc["maxLoopMs"] = maxLoopMsPub;
  doc["uptime"] = millis() / 1000;  // Время работы в секундах
  
  // Информация о тренде температуры (1 = рост, 0 = стабильно, -1 = падение)
  // Показываем только если есть рост (1) или падение (-1)
  int supplyTrend = getTemperatureTrend(&supplyHistory);
  int returnTrend = getTemperatureTrend(&returnHistory);
  int boilerTrend = getTemperatureTrend(&boilerHistory);
  int outdoorTrend = getTemperatureTrend(&outdoorHistory);
  int homeTrend = getTemperatureTrend(&homeHistory);
  
  // Добавляем тренды только если они показывают рост (1) или падение (-1)
  if (supplyTrend == 1) doc["supplyTrend"] = 1;
  else if (supplyTrend == -1) doc["supplyTrend"] = -1;
  
  if (returnTrend == 1) doc["returnTrend"] = 1;
  else if (returnTrend == -1) doc["returnTrend"] = -1;
  
  if (boilerTrend == 1) doc["boilerTrend"] = 1;
  else if (boilerTrend == -1) doc["boilerTrend"] = -1;
  
  if (outdoorTrend == 1) doc["outdoorTrend"] = 1;
  else if (outdoorTrend == -1) doc["outdoorTrend"] = -1;
  
  if (homeTrend == 1) doc["homeTrend"] = 1;
  else if (homeTrend == -1) doc["homeTrend"] = -1;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Диагностика системы (для обнаружения зависаний)
void handleDiagnostics() {
  DynamicJsonDocument doc(2048);
  unsigned long now = millis();
  
  // Информация о памяти
  doc["freeHeap"] = ESP.getFreeHeap();
  doc["minFreeHeap"] = ESP.getMinFreeHeap();
  doc["maxAllocHeap"] = ESP.getMaxAllocHeap();
  doc["heapSize"] = ESP.getHeapSize();
  
  // Информация о времени работы
  unsigned long uptime = now / 1000;
  doc["uptime"] = uptime;
  unsigned long hours = uptime / 3600;
  unsigned long minutes = (uptime % 3600) / 60;
  unsigned long seconds = uptime % 60;
  char uptimeStr[32];
  snprintf(uptimeStr, sizeof(uptimeStr), "%luh %lum %lus", hours, minutes, seconds);
  doc["uptimeFormatted"] = String(uptimeStr);
  
  // Загрузка CPU
  doc["cpuLoad"] = round(cpuLoad * 10) / 10.0;
  doc["maxLoopMs"] = maxLoopMsPub;
  
  // Информация о WiFi
  doc["wifiStatus"] = WiFi.status() == WL_CONNECTED ? "Connected" : "Disconnected";
  doc["wifiRSSI"] = WiFi.RSSI();
  if (WiFi.status() == WL_CONNECTED) {
    doc["wifiIP"] = WiFi.localIP().toString();
  } else {
    doc["wifiIP"] = WiFi.softAPIP().toString();
  }
  
  // Информация о MQTT
  doc["mqttConnected"] = mqttClient.connected();
  doc["mqttEnabled"] = mqttSettings.enabled;
  
  // Heartbeat - счетчик итераций loop()
  static unsigned long heartbeatCounter = 0;
  static unsigned long lastHeartbeatReset = 0;
  if (now - lastHeartbeatReset > 60000 || now < lastHeartbeatReset) {
    heartbeatCounter = 0;
    lastHeartbeatReset = now;
  }
  heartbeatCounter++;
  doc["heartbeatPerMinute"] = heartbeatCounter;
  
  // Информация о системе
  doc["systemEnabled"] = systemEnabled;
  doc["systemState"] = systemState;
  
  // Предупреждения
  JsonArray warnings = doc.createNestedArray("warnings");
  if (ESP.getFreeHeap() < 50000) warnings.add("Low free heap memory");
  if (ESP.getMinFreeHeap() < 30000) warnings.add("Very low minimum free heap");
  if (cpuLoad > 80.0) warnings.add("High CPU load");
  if (heartbeatCounter < 100) warnings.add("Low heartbeat - possible freeze");
  if (WiFi.status() != WL_CONNECTED) warnings.add("WiFi disconnected");
  if (mqttSettings.enabled && !mqttClient.connected()) warnings.add("MQTT disconnected");
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Установка уставки
void handleSetpoint() {
  if (server.hasArg("value")) {
    float value = server.arg("value").toFloat();
    // В режиме Комфорт уставка не меняется через этот API (используется targetHomeTemp)
    if (workMode == 1) {
      server.send(400, "application/json", "{\"error\":\"Use comfort settings API in Comfort mode\"}");
      return;
    }
    if (value >= 40 && value <= 80) {
      setpoint = value;
      autoSettings.setpoint = value;
      
      // Persist before reporting success or doing network work.
      const bool persisted = saveAutoSettingsToEEPROM();
      
      // Публикация уставки в MQTT (неблокирующая) — оба топика для пушей телефона
      if (mqttSettings.enabled && mqttClient.connected()) {
        String topic = mqttSettings.prefix + "/setpoint";
        mqttClient.publish(topic.c_str(), String(setpoint, 1).c_str(), false);
        String simpleTopic = mqttSettings.prefix + "/simple/setpoint";
        mqttClient.publish(simpleTopic.c_str(), String(setpoint, 1).c_str(), false);
      }
      char det[50];
      snprintf(det, sizeof(det), "WEB set=%.1fC", setpoint);
      logEvent("SETPOINT", det);
      
      DynamicJsonDocument doc(200);
      // The command is applied in RAM even if NVS is temporarily unavailable.
      // Report application and persistence separately so MQTT/UI do not disagree.
      doc["success"] = true;
      doc["persisted"] = persisted;
      if (!persisted) doc["storageError"] = "Setpoint applied; storage retry pending";
      doc["setpoint"] = setpoint;
      String response;
      serializeJson(doc, response);
      server.send(200, "application/json", response);
    } else {
      server.send(400, "application/json", "{\"error\":\"Invalid value\"}");
    }
  } else {
    server.send(400, "application/json", "{\"error\":\"Missing value parameter\"}");
  }
}

static void rejectFrostStop() {
  server.send(409, "application/json",
    "{\"success\":false,\"error\":\"Защита от замерзания: отключение насосов запрещено\",\"circuit1Enabled\":true,\"circuit2Enabled\":true}");
}

static bool rejectCircuitStop(const JsonDocument& doc) {
  if (!outdoorForcesPumps()) return false;
  if ((doc.containsKey("circuit1Enabled") && !doc["circuit1Enabled"].as<bool>()) ||
      (doc.containsKey("circuit2Enabled") && !doc["circuit2Enabled"].as<bool>())) {
    rejectFrostStop();
    return true;
  }
  return false;
}

// API: Управление устройствами
void handleControl() {
  if (server.hasArg("device") && server.hasArg("state")) {
    String device = server.arg("device");
    bool state = server.arg("state").toInt() == 1;
    if (!state && (device == "pump" || device == "pump2") && outdoorForcesPumps()) {
      rejectFrostStop();
      return;
    }
    
    bool manual = server.hasArg("manual") && server.arg("manual").toInt() == 1;  // Инженерное управление
    
    if (device == "fan") {
      if (state && (supplyGuard.fault || otaSafeMode)) {
        server.send(409, "application/json", "{\"error\":\"Fan blocked by safety\"}");
        return;
      }
      // Safety wins: запрет ручного ВКЛ при перегреве
      if (state && isSupplyTempValid()) {
        float ohLimit = (workMode == 1) ? comfortSettings.warningTemp : autoSettings.overheatTemp;
        if (supplyTemp >= ohLimit) {
          DynamicJsonDocument err(256);
          err["success"] = false;
          err["error"] = "Overheat protection: fan ON rejected";
          err["supplyTemp"] = supplyTemp;
          err["overheatTemp"] = ohLimit;
          String errResp;
          serializeJson(err, errResp);
          server.send(403, "application/json", errResp);
          return;
        }
      }
      setFanDesired(state);
      if (manual) {
        manualFanControl = true;
        lastManualControlTime = millis();
        KLog.print("[Инженерное] Вентилятор: ");
      } else {
        manualFanControl = false;
        KLog.print("Вентилятор: ");
      }
      KLog.print(state ? "ВКЛ" : "ВЫКЛ");
      KLog.println();
    } else if (device == "pump") {
      if (manual) {
        manualPumpControl = true;
        lastManualControlTime = millis();
        pumpState = state;
        int pumpLevel = state ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
        drivePumpPin(PIN_RELAY_PUMP, pumpLevel);
        KLog.print("[Инженерное] Насос1: ");
      } else {
        manualPumpControl = false;
        setPumpDesired(state);
        KLog.print("Насос1: ");
      }
      KLog.println(state ? "ВКЛ" : "ВЫКЛ");
    } else if (device == "pump2") {
      if (manual) {
        manualPump2Control = true;
        lastManualControlTime = millis();
        pump2State = state;
        int pump2Level = state ? HIGH : (relaySettings.pumpOffIsLow ? LOW : HIGH);
        drivePumpPin(PIN_RELAY_PUMP2, pump2Level);
        KLog.print("[Инженерное] Насос2: ");
      } else {
        manualPump2Control = false;
        setPump2Desired(state);
        KLog.print("Насос2: ");
      }
      KLog.println(state ? "ВКЛ" : "ВЫКЛ");
    } else if (device == "sensors") {
      sensorsRelayState = state;
      // Управление реле датчиков с учетом логики (обратная логика вентилятора)
      int sensorsLevel = state ? HIGH : (relaySettings.sensorsOffIsLow ? LOW : HIGH);
      digitalWrite(PIN_RELAY_SENSORS, sensorsLevel);
      sensorPowerChanged();
      KLog.print("[Реле датчиков] ");
      KLog.print(state ? "ВКЛ (HIGH)" : "ВЫКЛ (");
      KLog.print(relaySettings.sensorsOffIsLow ? "LOW" : "HIGH");
      KLog.println(")");
      
      // Автоматическое включение после SENSORS_RESET_DELAY
      if (!state) {
        sensorsResetPending = true;
        sensorsResetStartTime = millis();
        KLog.println("[Реле датчиков] Запланирован сброс через 500мс");
      }
    } else {
      server.send(400, "application/json", "{\"error\":\"Unknown device\"}");
      return;
    }
    
    DynamicJsonDocument doc(256);
    doc["success"] = true;
    doc["device"] = device;
    doc["state"] = state;
    doc["manual"] = manual;
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
  } else {
    server.send(400, "application/json", "{\"error\":\"Missing parameters\"}");
  }
}

// API: Настройки реле - GET
void handleRelaySettingsGet() {
  DynamicJsonDocument doc(384);
  doc["fanOffIsLow"] = relaySettings.fanOffIsLow;
  doc["pumpOffIsLow"] = relaySettings.pumpOffIsLow;
  doc["sensorsOffIsLow"] = relaySettings.sensorsOffIsLow;
  doc["sensorsRelayState"] = sensorsRelayState;
  doc["manualFanControl"] = manualFanControl;
  doc["manualPumpControl"] = manualPumpControl;
  doc["manualPump2Control"] = manualPump2Control;
  doc["frostProtection"] = outdoorForcesPumps();
  doc["circuit1Enabled"] = circuit1Enabled || outdoorForcesPumps();
  doc["circuit2Enabled"] = circuit2Enabled || outdoorForcesPumps();
  doc["pump2"] = pump2State;
  if (lastManualControlTime > 0) {
    unsigned long elapsed = millis() - lastManualControlTime;
    doc["manualControlRemaining"] = (MANUAL_CONTROL_TIMEOUT - elapsed) / 1000;  // секунды
  } else {
    doc["manualControlRemaining"] = 0;
  }
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Настройки реле - POST
void handleRelaySettingsPost() {
  if (server.hasArg("plain")) {
    String plainData = server.arg("plain");
    KLog.print("[Реле] Получены данные: ");
    KLog.println(plainData);
    
    DynamicJsonDocument doc(256);
    DeserializationError error = deserializeJson(doc, plainData);
    
    if (error) {
      KLog.print("[Реле] Ошибка парсинга JSON: ");
      KLog.println(error.c_str());
      server.send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
      return;
    }
    
    if (rejectCircuitStop(doc)) return;
    KLog.print("[Реле] Текущие настройки: fanOffIsLow=");
    KLog.print(relaySettings.fanOffIsLow ? "true" : "false");
    KLog.print(", pumpOffIsLow=");
    KLog.println(relaySettings.pumpOffIsLow ? "true" : "false");
    
    bool changed = false;
    if (doc.containsKey("fanOffIsLow")) {
      bool newValue = doc["fanOffIsLow"].as<bool>();
      KLog.print("[Реле] Новое значение fanOffIsLow: ");
      KLog.println(newValue ? "true" : "false");
      if (relaySettings.fanOffIsLow != newValue) {
        relaySettings.fanOffIsLow = newValue;
        changed = true;
        KLog.println("[Реле] ✓ fanOffIsLow изменено");
      }
    }
    if (doc.containsKey("pumpOffIsLow")) {
      bool newValue = doc["pumpOffIsLow"].as<bool>();
      KLog.print("[Реле] Новое значение pumpOffIsLow: ");
      KLog.println(newValue ? "true" : "false");
      if (relaySettings.pumpOffIsLow != newValue) {
        relaySettings.pumpOffIsLow = newValue;
        changed = true;
        KLog.println("[Реле] ✓ pumpOffIsLow изменено");
      }
    }
    if (doc.containsKey("sensorsOffIsLow")) {
      bool newValue = doc["sensorsOffIsLow"].as<bool>();
      KLog.print("[Реле] Новое значение sensorsOffIsLow: ");
      KLog.println(newValue ? "true" : "false");
      if (relaySettings.sensorsOffIsLow != newValue) {
        relaySettings.sensorsOffIsLow = newValue;
        changed = true;
        KLog.println("[Реле] ✓ sensorsOffIsLow изменено");
      }
    }
    if (doc.containsKey("circuit1Enabled")) {
      circuit1Enabled = doc["circuit1Enabled"].as<bool>();
      changed = true;
    }
    if (doc.containsKey("circuit2Enabled")) {
      circuit2Enabled = doc["circuit2Enabled"].as<bool>();
      changed = true;
    }
    
    relaySettingsSavePending = true;
    KLog.println("[Реле] Настройки EEPROM — отложенное сохранение");
    queuePumpCircuitApply(pumpState || pump2State || pumpCoastActive, false);
    syncRelays();
    
    DynamicJsonDocument responseDoc(384);
    responseDoc["success"] = true;
    responseDoc["fanOffIsLow"] = relaySettings.fanOffIsLow;
    responseDoc["pumpOffIsLow"] = relaySettings.pumpOffIsLow;
    responseDoc["sensorsOffIsLow"] = relaySettings.sensorsOffIsLow;
    responseDoc["circuit1Enabled"] = circuit1Enabled;
    responseDoc["circuit2Enabled"] = circuit2Enabled;
    String response;
    serializeJson(responseDoc, response);
    KLog.print("[Реле] Отправка ответа: ");
    KLog.println(response);
    server.send(200, "application/json", response);
  } else {
    KLog.println("[Реле] POST запрос без данных");
    server.send(400, "application/json", "{\"error\":\"No data\"}");
  }
}

// API: Контуры отопления (GET/POST)
void handleCircuits() {
  if (server.method() == HTTP_GET) {
    DynamicJsonDocument doc(256);
    doc["circuit1Enabled"] = circuit1Enabled || outdoorForcesPumps();
    doc["circuit2Enabled"] = circuit2Enabled || outdoorForcesPumps();
    doc["pump"] = pumpState;
    doc["pump2"] = pump2State;
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
    return;
  }
  if (server.method() == HTTP_POST) {
    if (!server.hasArg("plain")) {
      server.send(400, "application/json", "{\"error\":\"No data\"}");
      return;
    }
    DynamicJsonDocument doc(256);
    DeserializationError error = deserializeJson(doc, server.arg("plain"));
    if (error) {
      server.send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
      return;
    }
    if (rejectCircuitStop(doc)) return;
    unsigned long toggleNow = millis();
    bool circuitChanged = false;
    if (doc.containsKey("circuit1Enabled")) {
      bool newVal = doc["circuit1Enabled"].as<bool>();
      if (newVal != circuit1Enabled) {
        if (toggleNow - lastCircuitToggleMs < CIRCUIT_TOGGLE_MIN_MS && lastCircuitToggleMs != 0) {
          server.send(429, "application/json",
                      "{\"error\":\"Слишком частое переключение контура, подождите 2–3 с\"}");
          return;
        }
        circuit1Enabled = newVal;
        lastCircuitToggleMs = toggleNow;
        circuitChanged = true;
        logEvent("CIRC", newVal ? "Контур 1 разрешён" : "Контур 1 отключён");
      }
    }
    if (doc.containsKey("circuit2Enabled")) {
      bool newVal = doc["circuit2Enabled"].as<bool>();
      if (newVal != circuit2Enabled) {
        if (toggleNow - lastCircuitToggleMs < CIRCUIT_TOGGLE_MIN_MS && lastCircuitToggleMs != 0) {
          server.send(429, "application/json",
                      "{\"error\":\"Слишком частое переключение контура, подождите 2–3 с\"}");
          return;
        }
        circuit2Enabled = newVal;
        lastCircuitToggleMs = toggleNow;
        circuitChanged = true;
        logEvent("CIRC", newVal ? "Контур 2 разрешён" : "Контур 2 отключён");
      }
    }
    if (circuitChanged) {
      relaySettingsSavePending = true;
      queuePumpCircuitApply(pumpState || pump2State || pumpCoastActive, false);
      circuitsMqttPending = true;
    }
    DynamicJsonDocument responseDoc(256);
    responseDoc["success"] = true;
    responseDoc["circuit1Enabled"] = circuit1Enabled;
    responseDoc["circuit2Enabled"] = circuit2Enabled;
    responseDoc["pump"] = pumpState;
    responseDoc["pump2"] = pump2State;
    String response;
    serializeJson(responseDoc, response);
    server.send(200, "application/json", response);
    return;
  }
  server.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
}

// API: Настройки Авто - GET
void handleAutoSettingsGet() {
  DynamicJsonDocument doc(512);
  doc["setpoint"] = autoSettings.setpoint;
  doc["minTemp"] = autoSettings.minTemp;
  doc["maxTemp"] = autoSettings.maxTemp;
  doc["hysteresis"] = autoSettings.hysteresis;
  doc["inertiaTemp"] = autoSettings.inertiaTemp;
  doc["inertiaTime"] = autoSettings.inertiaTime;
  doc["overheatTemp"] = autoSettings.overheatTemp;
  doc["heatingTimeout"] = autoSettings.heatingTimeout;
  doc["ignitionCold"] = autoSettings.ignitionCold;
  doc["ignitionWarm"] = autoSettings.ignitionWarm;
  doc["extinguishMinutes"] = autoSettings.extinguishMinutes;
  doc["coalMinutes"] = autoSettings.coalMinutes;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Настройки Авто - POST
void handleAutoSettingsPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(1024);
    if (deserializeJson(doc, server.arg("plain")) || !doc.is<JsonObject>() ||
        (doc.containsKey("setpoint") &&
         (!doc["setpoint"].is<float>() ||
          !isfinite(doc["setpoint"].as<float>()) ||
          doc["setpoint"].as<float>() < 40 || doc["setpoint"].as<float>() > 80))) {
      server.send(400, "application/json", "{\"error\":\"Invalid settings/setpoint\"}");
      return;
    }
    
    auto validMinutes = [&](const char* name, int low, int high) {
      return !doc.containsKey(name) || (doc[name].is<int>() &&
             doc[name].as<int>() >= low && doc[name].as<int>() <= high);
    };
    if (!validMinutes("heatingTimeout", 10, 120) ||
        !validMinutes("ignitionCold", 1, 20) ||
        !validMinutes("ignitionWarm", 1, 10) ||
        !validMinutes("extinguishMinutes", 10, 60) ||
        !validMinutes("coalMinutes", 1, 10)) {
      server.send(400, "application/json", R"({"error":"Invalid timeout"})");
      return;
    }
    if (doc.containsKey("setpoint")) {
      float newSetpoint = doc["setpoint"].as<float>();
      if (newSetpoint != autoSettings.setpoint) {
        // Уставка изменилась - сбрасываем таймеры переключения вентилятора
        lastFanToggleTime = 0;
        lastFanToggleTemp = supplyTemp;
        KLog.println("[Auto] Setpoint changed - resetting fan toggle timers");
        char det[50];
        snprintf(det, sizeof(det), "SETTINGS set=%.1fC", newSetpoint);
        logEvent("SETPOINT", det);
      }
      autoSettings.setpoint = newSetpoint;
    }
    if (doc.containsKey("minTemp")) autoSettings.minTemp = doc["minTemp"];
    if (doc.containsKey("maxTemp")) autoSettings.maxTemp = doc["maxTemp"];
    if (doc.containsKey("hysteresis")) autoSettings.hysteresis = doc["hysteresis"];
    if (doc.containsKey("inertiaTemp")) autoSettings.inertiaTemp = doc["inertiaTemp"];
    if (doc.containsKey("inertiaTime")) autoSettings.inertiaTime = doc["inertiaTime"];
    if (doc.containsKey("overheatTemp")) autoSettings.overheatTemp = doc["overheatTemp"];
    if (doc.containsKey("heatingTimeout")) autoSettings.heatingTimeout = doc["heatingTimeout"];
    if (doc.containsKey("ignitionCold")) autoSettings.ignitionCold = doc["ignitionCold"];
    if (doc.containsKey("ignitionWarm")) autoSettings.ignitionWarm = doc["ignitionWarm"];
    if (doc.containsKey("extinguishMinutes")) autoSettings.extinguishMinutes = doc["extinguishMinutes"];
    if (doc.containsKey("coalMinutes")) autoSettings.coalMinutes = doc["coalMinutes"];
    
    setpoint = autoSettings.setpoint;
    
    // Сохраняем сразу при изменении через веб-интерфейс (это редкая операция)
    if (!saveAutoSettingsToEEPROM()) {
      server.send(503, "application/json", "{\"success\":false,\"error\":\"Storage failed; retry pending\"}");
      return;
    }
    server.send(200, "application/json", "{\"success\":true}");
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// API: Получение режима работы
void handleWorkModeGet() {
  DynamicJsonDocument doc(256);
  doc["mode"] = workMode;
  doc["modeName"] = (workMode == 0) ? "Авто" : "Комфорт";
  doc["comfortState"] = comfortState;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Установка режима работы
void handleWorkModePost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(256);
    deserializeJson(doc, server.arg("plain"));
    
    if (doc.containsKey("mode")) {
      int newMode = doc["mode"];
      if (newMode == 0 || newMode == 1) {
        // Проверка: нельзя переключиться в режим Комфорт, если датчик температуры дома offline
        if (newMode == 1 && !isHomeTempSensorValid(millis())) {
          server.send(400, "application/json", "{\"error\":\"Home temperature sensor offline. Cannot switch to Comfort mode.\"}");
          return;
        }
        
        workMode = newMode;
        // Сброс состояний при переключении
        comfortState = "WAIT";
        comfortStateStartTime = 0;
        homeTempAtStateStart = 0.0;
        heatingStartTime = 0;
        
        saveWorkModeToEEPROM();
        logEvent("MODE", (workMode == 0) ? "Режим: Авто" : "Режим: Комфорт");
        
        server.send(200, "application/json", "{\"success\":true,\"mode\":" + String(workMode) + "}");
      } else {
        server.send(400, "application/json", "{\"error\":\"Invalid mode\"}");
      }
    } else {
      server.send(400, "application/json", "{\"error\":\"Missing mode parameter\"}");
    }
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// API: Получение настроек комфорт
void handleComfortSettingsGet() {
  DynamicJsonDocument doc(1024);
  doc["targetHomeTemp"] = comfortSettings.targetHomeTemp;
  doc["minBoilerTemp"] = comfortSettings.minBoilerTemp;
  doc["maxBoilerTemp"] = comfortSettings.maxBoilerTemp;
  doc["waitTemp"] = comfortSettings.waitTemp;
  doc["catchUpTemp"] = comfortSettings.catchUpTemp;
  doc["waitCoolingTime"] = comfortSettings.waitCoolingTime;
  doc["waitAfterHeating1Time"] = comfortSettings.waitAfterHeating1Time;
  doc["waitAfterReductionTime"] = comfortSettings.waitAfterReductionTime;
  doc["inertiaCheckInterval"] = comfortSettings.inertiaCheckInterval;
  doc["hysteresisOn"] = comfortSettings.hysteresisOn;
  doc["hysteresisOff"] = comfortSettings.hysteresisOff;
  doc["hysteresisBoiler"] = comfortSettings.hysteresisBoiler;
  doc["warningTemp"] = comfortSettings.warningTemp;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Сохранение настроек комфорт
void handleComfortSettingsPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(1024);
    deserializeJson(doc, server.arg("plain"));
    
    bool targetHomeTempChanged = false;
    if (doc.containsKey("targetHomeTemp")) {
      float oldTarget = comfortSettings.targetHomeTemp;
      comfortSettings.targetHomeTemp = doc["targetHomeTemp"];
      if (abs(oldTarget - comfortSettings.targetHomeTemp) > 0.1) {
        targetHomeTempChanged = true;
      }
    }
    if (doc.containsKey("minBoilerTemp")) comfortSettings.minBoilerTemp = doc["minBoilerTemp"];
    if (doc.containsKey("maxBoilerTemp")) comfortSettings.maxBoilerTemp = doc["maxBoilerTemp"];
    if (doc.containsKey("waitTemp")) comfortSettings.waitTemp = doc["waitTemp"];
    if (doc.containsKey("catchUpTemp")) comfortSettings.catchUpTemp = doc["catchUpTemp"];
    if (doc.containsKey("waitCoolingTime")) comfortSettings.waitCoolingTime = doc["waitCoolingTime"];
    if (doc.containsKey("waitAfterHeating1Time")) comfortSettings.waitAfterHeating1Time = doc["waitAfterHeating1Time"];
    if (doc.containsKey("waitAfterReductionTime")) comfortSettings.waitAfterReductionTime = doc["waitAfterReductionTime"];
    if (doc.containsKey("inertiaCheckInterval")) comfortSettings.inertiaCheckInterval = doc["inertiaCheckInterval"];
    if (doc.containsKey("hysteresisOn")) comfortSettings.hysteresisOn = doc["hysteresisOn"];
    if (doc.containsKey("hysteresisOff")) comfortSettings.hysteresisOff = doc["hysteresisOff"];
    if (doc.containsKey("hysteresisBoiler")) comfortSettings.hysteresisBoiler = doc["hysteresisBoiler"];
    if (doc.containsKey("warningTemp")) comfortSettings.warningTemp = doc["warningTemp"];
    
    // При изменении целевой температуры сбрасываем счетчики ожиданий
    if (targetHomeTempChanged && workMode == 1) {
      comfortStateStartTime = 0;
      homeTempAtStateStart = homeTemp;
      // Если температура уже достигла целевой, переходим в MAINTAIN
      if (homeTemp >= comfortSettings.targetHomeTemp) {
        comfortState = "MAINTAIN";
      } else {
        comfortState = "WAIT";
      }
    }
    
    saveComfortSettingsToEEPROM();
    
    server.send(200, "application/json", "{\"success\":true}");
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// API: Настройки MQTT - GET
void handleMqttSettingsGet() {
  DynamicJsonDocument doc(512);
  doc["enabled"] = mqttSettings.enabled;
  doc["server"] = mqttSettings.server;
  doc["port"] = mqttSettings.port;
  doc["useTLS"] = mqttSettings.useTLS;
  doc["user"] = mqttSettings.user;
  doc["password"] = mqttSettings.password;
  doc["prefix"] = mqttSettings.prefix;
  doc["tempInterval"] = mqttSettings.tempInterval;
  doc["stateInterval"] = mqttSettings.stateInterval;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Настройки MQTT - POST
void handleMqttSettingsPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(1024);
    deserializeJson(doc, server.arg("plain"));
    
    if (doc.containsKey("enabled")) mqttSettings.enabled = doc["enabled"];
    if (doc.containsKey("server")) mqttSettings.server = doc["server"].as<String>();
    if (doc.containsKey("port")) mqttSettings.port = doc["port"];
    if (doc.containsKey("useTLS")) mqttSettings.useTLS = doc["useTLS"];
    if (doc.containsKey("user")) mqttSettings.user = doc["user"].as<String>();
    if (doc.containsKey("password")) mqttSettings.password = doc["password"].as<String>();
    if (doc.containsKey("prefix")) mqttSettings.prefix = doc["prefix"].as<String>();
    if (doc.containsKey("tempInterval")) mqttSettings.tempInterval = doc["tempInterval"];
    if (doc.containsKey("stateInterval")) mqttSettings.stateInterval = doc["stateInterval"];
    
    saveMqttSettingsToEEPROM();
    
    // Переподключение MQTT клиента
    if (mqttSettings.enabled) {
      // Публикуем offline перед отключением
      if (mqttClient.connected()) {
        String statusTopic = mqttSettings.prefix + "/status";
        mqttClient.publish(statusTopic.c_str(), "offline", true);  // true = retain
        String onlineTopic = mqttSettings.prefix + "/online";
        mqttClient.publish(onlineTopic.c_str(), "0", true);
        // Неблокирующая задержка для публикации MQTT
        unsigned long startTime = millis();
        for (int i = 0; i < 10; i++) {
          yield();
          mqttClient.loop();
          if (millis() - startTime >= 100 || millis() < startTime) break;
        }
      }
      mqttClient.disconnect();
      mqttConnect();
    } else {
      // Публикуем offline перед отключением
      if (mqttClient.connected()) {
        String statusTopic = mqttSettings.prefix + "/status";
        mqttClient.publish(statusTopic.c_str(), "offline", true);  // true = retain
        String onlineTopic = mqttSettings.prefix + "/online";
        mqttClient.publish(onlineTopic.c_str(), "0", true);
        // Неблокирующая задержка для публикации MQTT
        unsigned long startTime = millis();
        for (int i = 0; i < 10; i++) {
          yield();
          mqttClient.loop();
          if (millis() - startTime >= 100 || millis() < startTime) break;
        }
      }
      mqttClient.disconnect();
    }
    
    server.send(200, "application/json", "{\"success\":true}");
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// API: Тест MQTT подключения
void handleMqttTest() {
  bool connected = mqttConnect();
  DynamicJsonDocument doc(200);
  doc["success"] = connected;
  if (connected) {
    doc["message"] = "Подключение успешно";
  } else {
    doc["message"] = "Ошибка подключения: " + String(mqttClient.state());
  }
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Запуск розжига
void handleIgnition() {
  if (systemState == "COAL_BURNED" || systemState == "HEATING_TIMEOUT") {
    clearSoftStopFaults("web_ignition");
    boilerExtinguished = true;
  }
  if (boilerExtinguished || systemState == "КОТЕЛ_ПОГАС" || systemState == "ОШИБКА_РОЗЖИГА" ||
      systemState == "COAL_BURNED" || systemState == "HEATING_TIMEOUT") {
    startIgnition();
    if (!systemEnabled) {
      systemEnabled = true;
      saveSystemEnabledToEEPROM();
      queueSystemEnabledMqtt();
    }
    DynamicJsonDocument doc(200);
    doc["success"] = true;
    doc["message"] = "Розжиг запущен";
    doc["systemEnabled"] = systemEnabled;
    doc["state"] = supplyGuard.fault ? "SENSOR_FAULT" : systemState;
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
  } else {
    DynamicJsonDocument doc(200);
    doc["success"] = false;
    doc["message"] = "Розжиг недоступен. Котел не погас.";
    String response;
    serializeJson(doc, response);
    server.send(400, "application/json", response);
  }
}

// Функция сброса всех таймеров при выключении системы
void resetAllTimers() {
  fanStartTime = 0;
  heatingStartTime = 0;
  coalFeedingStartTime = 0;
  ignitionStartTime = 0;
  sensorsResetStartTime = 0;
  lastManualControlTime = 0;
  lastAutoSettingsChange = 0;
  lastHomeTempUpdate = 0;
  lastSensorsDetectedTime = 0;
  lastValidSupplyTempTime = 0;
  lastValidReturnTempTime = 0;
  lastValidBoilerTempTime = 0;
  lastValidOutdoorTempTime = 0;
  tempRequestTime = 0;
  tempRequestPending = false;
  requestFreshConversion = true;
  lastPumpRunTime = 0;
  coalBurnedCheckStart = 0;
  wifiScanStartTime = 0;
  lastFanToggleTime = 0;
  pendingRebootTime = 0;
  maxTempDuringFan = 0.0;
  boilerExtinguished = false;
  ignitionInProgress = false;
  coalFeedingActive = false;
  sensorsResetPending = false;
  sensorsAutoResetInProgress = false;
  systemState = "IDLE";
  KLog.println("[TIMERS] Все таймеры сброшены");
}

// Функция определения состояния системы при запуске
void determineSystemStateOnStartup() {
  KLog.println("[STARTUP] Определение состояния системы...");

  // После сброса питания всегда рабочий режим (не оставляем sticky OFF после COAL_BURNED)
  systemEnabled = true;
  boilerExtinguished = false;
  ignitionInProgress = false;
  ignitionStartTime = 0;
  coalFeedingActive = false;
  coalBurnedCheckStart = 0;
  heatingStartTime = 0;
  pumpCoastActive = false;
  pumpCoastStartTime = 0;
  pumpStableSince = 0;
  if (systemState == "КОТЕЛ_ПОГАС" || systemState == "ОШИБКА_РОЗЖИГА" ||
      systemState == "COAL_BURNED" || systemState == "HEATING_TIMEOUT" ||
      systemState == "" || systemState == "РОЗЖИГ") {
    systemState = "IDLE";
  }
  saveSystemEnabledToEEPROM();
  setFanDesired(false);
  
  // Инициализируем время обнаружения датчиков, если оно не было установлено
  if (lastSensorsDetectedTime == 0) {
    lastSensorsDetectedTime = millis();
  }
  
  // Инициализируем время валидных показаний, если они не были установлены
  unsigned long now = millis();
  if (lastValidSupplyTempTime == 0) {
    lastValidSupplyTempTime = now;
  }
  if (lastValidReturnTempTime == 0) {
    lastValidReturnTempTime = now;
  }
  if (lastValidBoilerTempTime == 0) {
    lastValidBoilerTempTime = now;
  }
  if (lastValidOutdoorTempTime == 0) {
    lastValidOutdoorTempTime = now;
  }
  
  // Определяем начальное состояние на основе текущих условий
  // Если вентилятор или насос включены, но таймеры не установлены - сбрасываем состояние
  if (fanState && fanStartTime == 0) {
    // Вентилятор включен, но таймер не установлен - возможно, это было до перезагрузки
    // Устанавливаем таймер с текущего времени
    fanStartTime = now;
    heatingStartTime = now;
    heatProgress.begin(supplyTemp);
    KLog.println("[STARTUP] Вентилятор включен - устанавливаем таймеры");
  }
  
  if (pumpState && lastPumpRunTime == 0) {
    lastPumpRunTime = now;
    KLog.println("[STARTUP] Насос включен - устанавливаем таймер");
  }
  
  // Устанавливаем начальное состояние, если оно не определено
  if (systemState == "" || systemState == "IDLE") {
    if (fanState) {
      systemState = "HEATING";
    } else {
      systemState = "IDLE";
    }
  }
  
  KLog.print("[STARTUP] Текущее состояние: ");
  KLog.println(systemState);
  KLog.print("[STARTUP] Система включена: ");
  KLog.println(systemEnabled ? "Да" : "Нет");
  KLog.print("[STARTUP] Вентилятор: ");
  KLog.println(fanState ? "Включен" : "Выключен");
  KLog.print("[STARTUP] Насос: ");
  KLog.println(pumpState ? "Включен" : "Выключен");
}

// API: Управление системой (включение/выключение)
void handleSystemControl() {
  if (server.hasArg("enabled")) {
    bool enable = server.arg("enabled").toInt() == 1;
    applySystemEnable(enable, "web");
    
    DynamicJsonDocument doc(256);
    doc["success"] = true;
    doc["systemEnabled"] = systemEnabled;
    doc["state"] = supplyGuard.fault ? "SENSOR_FAULT" : systemState;
    doc["pumpCoastActive"] = pumpCoastActive;
    if (enable && (systemState == "РОЗЖИГ" || ignitionInProgress)) {
      doc["message"] = "Розжиг запущен";
    } else if (!enable && pumpCoastActive) {
      doc["message"] = "Система выключена, насос на выбеге";
    }
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
  } else {
    server.send(400, "application/json", "{\"error\":\"Missing enabled parameter\"}");
  }
}

// API: Сброс состояния системы (погас, ошибка розжига и т.д.)
void handleSystemReset() {
  // Сбрасываем состояние погасания и ошибок
  boilerExtinguished = false;
  ignitionInProgress = false;
  ignitionStartTime = 0;
  coalBurnedCheckStart = 0;
  heatingStartTime = 0;
  
  // Сбрасываем состояние системы, если оно было в ошибке / soft-stop
  if (systemState == "КОТЕЛ_ПОГАС" || systemState == "ОШИБКА_РОЗЖИГА" ||
      systemState == "COAL_BURNED" || systemState == "HEATING_TIMEOUT") {
    systemState = "IDLE";
  }
  
  // Сбрасываем таймеры, связанные с погасанием
  fanStartTime = 0;
  maxTempDuringFan = 0.0;
  
  KLog.println("[API] Сброс состояния системы выполнен");
  logEvent("SYSTEM_RESET", "web");
  
  DynamicJsonDocument doc(200);
  doc["success"] = true;
  doc["message"] = "Состояние сброшено";
  doc["boilerExtinguished"] = false;
  doc["ignitionInProgress"] = false;
  doc["systemState"] = systemState;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: WiFi информация
void handleWiFiInfo() {
  DynamicJsonDocument doc(256);
  doc["ssid"] = WiFi.SSID();
  doc["ip"] = WiFi.localIP().toString();
  doc["rssi"] = WiFi.RSSI();
  doc["mac"] = WiFi.macAddress();
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Сканирование WiFi сетей (асинхронное)
void handleWiFiScan() {
  // Если сканирование уже идет, возвращаем статус
  if (wifiScanInProgress) {
    DynamicJsonDocument doc(200);
    doc["scanning"] = true;
    doc["message"] = "Сканирование в процессе...";
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
    return;
  }
  
  // Запускаем асинхронное сканирование
  wifiScanInProgress = true;
  wifiScanStartTime = millis();
  WiFi.scanNetworks(true, true);  // async=true, show_hidden=true
  
  DynamicJsonDocument doc(200);
  doc["scanning"] = true;
  doc["message"] = "Сканирование запущено";
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// Функция обработки результатов сканирования WiFi
void processWiFiScanResults() {
  if (!wifiScanInProgress) {
    return;
  }
  
  int n = WiFi.scanComplete();
  
  // Сканирование еще не завершено
  if (n == WIFI_SCAN_RUNNING) {
    // Проверка таймаута (максимум 10 секунд) с защитой от переполнения millis()
    unsigned long now = millis();
    unsigned long elapsed = (now >= wifiScanStartTime) ? (now - wifiScanStartTime) : (ULONG_MAX - wifiScanStartTime + now);
    if (elapsed > 10000) {
      WiFi.scanDelete();
      wifiScanInProgress = false;
    }
    return;
  }
  
  // Сканирование завершено
  wifiScanInProgress = false;
  wifiScanResult = n;
  
  
  // Результаты будут отправлены при следующем запросе
}

// API: Получение результатов сканирования WiFi
void handleWiFiScanResults() {
  DynamicJsonDocument doc(4096);
  
  if (wifiScanInProgress) {
    doc["scanning"] = true;
    doc["message"] = "Сканирование в процессе...";
  } else {
    // Читаем результаты напрямую из WiFi
    int n = WiFi.scanComplete();
    
    // Если сканирование не было выполнено, возвращаем пустой результат
    if (n == WIFI_SCAN_FAILED || n == WIFI_SCAN_RUNNING) {
      doc["count"] = 0;
      doc["success"] = true;
      doc["scanning"] = false;
      JsonArray networks = doc.createNestedArray("networks");
    } else {
      JsonArray networks = doc.createNestedArray("networks");
      
      if (n > 0) {
        for (int i = 0; i < n && i < 20; i++) {  // Ограничение до 20 сетей
          JsonObject network = networks.createNestedObject();
          String ssid = WiFi.SSID(i);
          network["ssid"] = ssid.length() > 0 ? ssid : "(скрытая сеть)";
          network["rssi"] = WiFi.RSSI(i);
          network["channel"] = WiFi.channel(i);
          
          // Определение типа шифрования
          wifi_auth_mode_t auth = WiFi.encryptionType(i);
          String authStr = "Неизвестно";
          if (auth == WIFI_AUTH_OPEN) authStr = "Открытая";
          else if (auth == WIFI_AUTH_WEP) authStr = "WEP";
          else if (auth == WIFI_AUTH_WPA_PSK) authStr = "WPA";
          else if (auth == WIFI_AUTH_WPA2_PSK) authStr = "WPA2";
          else if (auth == WIFI_AUTH_WPA_WPA2_PSK) authStr = "WPA/WPA2";
          else if (auth == WIFI_AUTH_WPA2_ENTERPRISE) authStr = "WPA2 Enterprise";
          else if (auth == WIFI_AUTH_WPA3_PSK) authStr = "WPA3";
          else if (auth == WIFI_AUTH_WPA2_WPA3_PSK) authStr = "WPA2/WPA3";
          
          network["encryption"] = authStr;
          network["hidden"] = (ssid.length() == 0);
        }
      }
      
      doc["count"] = n;
      doc["success"] = true;
      doc["scanning"] = false;
    }
  }
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Получение настроек WiFi
void handleWiFiSettingsGet() {
  DynamicJsonDocument doc(512);
  doc["primarySSID"] = wifiSettings.primarySSID;
  doc["primaryPassword"] = wifiSettings.primaryPassword;
  doc["backupSSID"] = wifiSettings.backupSSID;
  doc["backupPassword"] = wifiSettings.backupPassword;
  doc["useBackup"] = wifiSettings.useBackup;
  doc["antennaTuning"] = wifiSettings.antennaTuning;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Сохранение настроек WiFi
void handleWiFiSettingsPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(512);
    deserializeJson(doc, server.arg("plain"));
    
    if (doc.containsKey("primarySSID")) wifiSettings.primarySSID = doc["primarySSID"].as<String>();
    if (doc.containsKey("primaryPassword")) wifiSettings.primaryPassword = doc["primaryPassword"].as<String>();
    if (doc.containsKey("backupSSID")) wifiSettings.backupSSID = doc["backupSSID"].as<String>();
    if (doc.containsKey("backupPassword")) wifiSettings.backupPassword = doc["backupPassword"].as<String>();
    if (doc.containsKey("useBackup")) wifiSettings.useBackup = doc["useBackup"];
    if (doc.containsKey("antennaTuning")) wifiSettings.antennaTuning = doc["antennaTuning"];
    
    saveWiFiSettingsToEEPROM();
    
    server.send(200, "application/json", "{\"success\":true}");
    
    // Перезагрузка для применения настроек
    pendingRebootTime = millis() + 1000;
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// API: Получение уровня сигнала WiFi для настройки антенны
void handleWiFiSignalStrength() {
  DynamicJsonDocument doc(128);
  if (WiFi.status() == WL_CONNECTED) {
    int rssi = WiFi.RSSI();
    doc["rssi"] = rssi;
    // Конвертация RSSI в проценты: -100 dBm = 0%, -50 dBm = 100%
    // Формула: percentage = 2 * (RSSI + 100) для диапазона -100 до -50
    int percentage = 0;
    if (rssi >= -50) {
      percentage = 100;
    } else if (rssi <= -100) {
      percentage = 0;
    } else {
      percentage = 2 * (rssi + 100);
    }
    doc["percentage"] = percentage;
    doc["connected"] = true;
    doc["ssid"] = WiFi.SSID();
  } else {
    doc["rssi"] = 0;
    doc["percentage"] = 0;
    doc["connected"] = false;
    doc["ssid"] = "";
  }
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Сброс WiFi
void handleWiFiReset() {
  server.send(200, "application/json", "{\"success\":true}");
  // Неблокирующий сброс - перезагрузка произойдет после отправки ответа
  wifiManager.resetSettings();
  // Очищаем сохраненные настройки
  wifiSettings.primarySSID = "";
  wifiSettings.primaryPassword = "";
  wifiSettings.backupSSID = "";
  wifiSettings.backupPassword = "";
  saveWiFiSettingsToEEPROM();
  // Устанавливаем время для перезагрузки
  pendingRebootTime = millis() + 500;  // Перезагрузка через 500мс
}

// API: Сканирование датчиков (обе шины)
// Scanning must not restart a conversion or return an unconverted scratchpad.
float scannedTemperature(const String& addr, DallasTemperature& bus, const DeviceAddress rom, bool ready) {
  uint32_t now = millis();
  if (addr.equalsIgnoreCase(sensorMapping.supply)) return supplyAvailable() ? supplyTemp : DEVICE_DISCONNECTED_C;
  if (addr.equalsIgnoreCase(sensorMapping.return_sensor)) return returnFilter.fresh(now) ? returnTemp : DEVICE_DISCONNECTED_C;
  if (addr.equalsIgnoreCase(sensorMapping.boiler)) return boilerFilter.fresh(now) ? boilerTemp : DEVICE_DISCONNECTED_C;
  if (addr.equalsIgnoreCase(sensorMapping.outside)) return outsideFilter.fresh(now) ? outdoorTemp : DEVICE_DISCONNECTED_C;
  // Unmapped devices have no confirmation history. Never use a default value.
  if (!ready || uint32_t(now - lastConversionAt) > SupplyGuard::sampleGapMs) return DEVICE_DISCONNECTED_C;
  float temp = bus.getTempC(rom);
  return temp == 85.0f ? DEVICE_DISCONNECTED_C : temp;
}

void handleSensorsScan() {
  tempRequestPending = false;
  requestFreshConversion = true;
  KLog.println("Сканирование датчиков DS18B20 на обеих шинах...");
  
  DynamicJsonDocument doc(2048);
  JsonArray sensorsArray = doc.createNestedArray("sensors");
  
  int totalCount = 0;
  
  // Сканирование первой шины (GPIO 4: Подача, Обратка)
  KLog.println("Шина 1 (GPIO 4):");
  sensors1.begin();
  int deviceCount1 = sensors1.getDeviceCount();
  KLog.print("Найдено датчиков на шине 1: ");
  KLog.println(deviceCount1);
  
  if (deviceCount1 > 0) {
    DeviceAddress deviceAddress;
    for (int i = 0; i < deviceCount1 && i < 10; i++) {
      if (sensors1.getAddress(deviceAddress, i)) {
        JsonObject sensor = sensorsArray.createNestedObject();
        
        String addressStr = "";
        for (uint8_t j = 0; j < 8; j++) {
          if (deviceAddress[j] < 16) addressStr += "0";
          addressStr += String(deviceAddress[j], HEX);
        }
        addressStr.toUpperCase();
        
        sensor["address"] = addressStr;
        sensor["bus"] = 1;  // Номер шины
        sensor["pin"] = PIN_DS18B20_1;
        
        float temp = scannedTemperature(addressStr, sensors1, deviceAddress, firstBusReady);
        
        if (SupplyGuard::validReading(temp)) sensor["temperature"] = temp;
        else sensor["temperature"] = nullptr;
        
        KLog.print("  Датчик ");
        KLog.print(i);
        KLog.print(": ");
        KLog.print(addressStr);
        KLog.print(" = ");
        KLog.print(temp);
        KLog.println("°C");
        totalCount++;
      }
    }
  }
  
  // Сканирование второй шины (GPIO 5: Котельная, Улица)
  KLog.println("Шина 2 (GPIO 5):");
  sensors2.begin();
  int deviceCount2 = sensors2.getDeviceCount();
  KLog.print("Найдено датчиков на шине 2: ");
  KLog.println(deviceCount2);
  
  if (deviceCount2 > 0) {
    DeviceAddress deviceAddress;
    for (int i = 0; i < deviceCount2 && i < 10; i++) {
      if (sensors2.getAddress(deviceAddress, i)) {
        JsonObject sensor = sensorsArray.createNestedObject();
        
        String addressStr = "";
        for (uint8_t j = 0; j < 8; j++) {
          if (deviceAddress[j] < 16) addressStr += "0";
          addressStr += String(deviceAddress[j], HEX);
        }
        addressStr.toUpperCase();
        
        sensor["address"] = addressStr;
        sensor["bus"] = 2;  // Номер шины
        sensor["pin"] = PIN_DS18B20_2;
        
        float temp = scannedTemperature(addressStr, sensors2, deviceAddress, secondBusReady);
        
        if (SupplyGuard::validReading(temp)) sensor["temperature"] = temp;
        else sensor["temperature"] = nullptr;
        
        KLog.print("  Датчик ");
        KLog.print(i);
        KLog.print(": ");
        KLog.print(addressStr);
        KLog.print(" = ");
        KLog.print(temp);
        KLog.println("°C");
        totalCount++;
      }
    }
  }
  
  KLog.print("Всего найдено датчиков: ");
  KLog.println(totalCount);
  
  doc["count"] = totalCount;
  doc["countBus1"] = deviceCount1;
  doc["countBus2"] = deviceCount2;
  doc["success"] = true;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Привязка датчиков - GET
void handleSensorsMappingGet() {
  DynamicJsonDocument doc(256);
  doc["supply"] = sensorMapping.supply;
  doc["return"] = sensorMapping.return_sensor;
  doc["boiler"] = sensorMapping.boiler;
  doc["outside"] = sensorMapping.outside;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Привязка датчиков - POST
void handleSensorsMappingPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(256);
    deserializeJson(doc, server.arg("plain"));
    
    // Сохраняем старые значения для проверки изменений
    String oldSupply = sensorMapping.supply;
    String oldReturn = sensorMapping.return_sensor;
    String oldBoiler = sensorMapping.boiler;
    String oldOutside = sensorMapping.outside;
    
    if (doc.containsKey("supply")) sensorMapping.supply = doc["supply"].as<String>();
    if (doc.containsKey("return")) sensorMapping.return_sensor = doc["return"].as<String>();
    if (doc.containsKey("boiler")) sensorMapping.boiler = doc["boiler"].as<String>();
    if (doc.containsKey("outside")) sensorMapping.outside = doc["outside"].as<String>();
    
    // Сбрасываем таймеры и значения для измененных датчиков
    unsigned long now = millis();
    if (sensorMapping.supply != oldSupply) {
      supplyFilter = TemperatureFilter{};
      lastValidSupplyTempTime = 0;
      supplyTemp = 0.0;
      supplyGuard.sample(millis(), 0, false);
      supplyGuard.seen = false;
      supplyHistory = {{0}, 0, 0, 0, false};
      KLog.println("[Привязка датчиков] Сброшен датчик подачи");
    }
    if (sensorMapping.return_sensor != oldReturn) {
      returnFilter = TemperatureFilter{};
      lastValidReturnTempTime = 0;
      returnTemp = 0.0;
      KLog.println("[Привязка датчиков] Сброшен датчик обратки");
    }
    if (sensorMapping.boiler != oldBoiler) {
      boilerFilter = TemperatureFilter{};
      lastValidBoilerTempTime = 0;
      boilerTemp = 0.0;
      KLog.println("[Привязка датчиков] Сброшен датчик котельной");
    }
    if (sensorMapping.outside != oldOutside) {
      outsideFilter = TemperatureFilter{};
      lastValidOutdoorTempTime = 0;
      outdoorTemp = 0.0;
      KLog.println("[Привязка датчиков] Сброшен датчик улицы");
    }
    
    saveSensorMappingToEEPROM();
    
    server.send(200, "application/json", "{\"success\":true}");
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// Функции для работы с обновлениями через GitHub
void saveUpdateSettingsToEEPROM() {
  String json;
  DynamicJsonDocument doc(2048);
  doc["autoCheckEnabled"] = updateSettings.autoCheckEnabled;
  doc["checkInterval"] = updateSettings.checkInterval;
  JsonObject tunnel = doc.createNestedObject("tunnel");
  tunnel["enabled"] = tunnelSettings.enabled;
  tunnel["vpsHost"] = tunnelSettings.vpsHost;
  tunnel["vpsPort"] = tunnelSettings.vpsPort;
  tunnel["authToken"] = tunnelSettings.authToken;
  tunnel["remotePort"] = tunnelSettings.remotePort;
  tunnel["localTargetPort"] = tunnelSettings.localTargetPort;
  tunnel["publicUrl"] = tunnelSettings.publicUrl;
  tunnel["tunnelName"] = tunnelSettings.tunnelName;
  serializeJson(doc, json);
  
  if (doc.overflowed() || !writeSettingsJson("update", json)) {
    settingsStoreError = true;
    KLog.println("Settings write failed");
  }
  KLog.println("Update settings saved to EEPROM");
}

void loadUpdateSettingsFromEEPROM() {
  String json = readSettingsJson("update");
  if (json.length() > 0) {
    if (json.length() <= SETTINGS_JSON_MAX) {
      DynamicJsonDocument doc(2048);
      deserializeJson(doc, json);
      if (doc.containsKey("autoCheckEnabled")) updateSettings.autoCheckEnabled = doc["autoCheckEnabled"];
      if (doc.containsKey("checkInterval")) updateSettings.checkInterval = doc["checkInterval"];
      if (doc.containsKey("tunnel")) {
        JsonObject tunnel = doc["tunnel"];
        if (tunnel.containsKey("enabled")) tunnelSettings.enabled = tunnel["enabled"];
        if (tunnel.containsKey("vpsHost")) tunnelSettings.vpsHost = tunnel["vpsHost"].as<String>();
        if (tunnel.containsKey("vpsPort")) tunnelSettings.vpsPort = tunnel["vpsPort"];
        if (tunnel.containsKey("authToken")) tunnelSettings.authToken = tunnel["authToken"].as<String>();
        if (tunnel.containsKey("remotePort")) tunnelSettings.remotePort = tunnel["remotePort"];
        if (tunnel.containsKey("localTargetPort")) tunnelSettings.localTargetPort = tunnel["localTargetPort"];
        if (tunnel.containsKey("publicUrl")) tunnelSettings.publicUrl = tunnel["publicUrl"].as<String>();
        if (tunnel.containsKey("tunnelName")) tunnelSettings.tunnelName = tunnel["tunnelName"].as<String>();
      }
    }
  }
}

String buildFrpcConfig() {
  String serverAddr = tunnelSettings.vpsHost;
  serverAddr.trim();
  String token = tunnelSettings.authToken;
  token.trim();
  String tunnelName = tunnelSettings.tunnelName;
  tunnelName.trim();
  if (tunnelName.length() == 0) {
    tunnelName = "esp_kotel";
  }

  String cfg = "";
  cfg += "serverAddr = \"" + serverAddr + "\"\n";
  cfg += "serverPort = " + String(tunnelSettings.vpsPort) + "\n";
  if (token.length() > 0) {
    cfg += "\n[auth]\n";
    cfg += "method = \"token\"\n";
    cfg += "token = \"" + token + "\"\n";
  }
  cfg += "\n[[proxies]]\n";
  cfg += "name = \"" + tunnelName + "\"\n";
  cfg += "type = \"tcp\"\n";
  cfg += "localIP = \"127.0.0.1\"\n";
  cfg += "localPort = " + String(tunnelSettings.localTargetPort) + "\n";
  cfg += "remotePort = " + String(tunnelSettings.remotePort) + "\n";
  return cfg;
}

void saveOtaResult(uint8_t status, const char* fromVer, const char* toVer, const char* message) {
  otaResult.status = status;
  strncpy(otaResult.fromVersion, fromVer ? fromVer : "", sizeof(otaResult.fromVersion) - 1);
  otaResult.fromVersion[sizeof(otaResult.fromVersion) - 1] = '\0';
  strncpy(otaResult.toVersion, toVer ? toVer : "", sizeof(otaResult.toVersion) - 1);
  otaResult.toVersion[sizeof(otaResult.toVersion) - 1] = '\0';
  strncpy(otaResult.message, message ? message : "", sizeof(otaResult.message) - 1);
  otaResult.message[sizeof(otaResult.message) - 1] = '\0';
  otaResult.bootCountAtSave = bootCount;

  if (otaPrefs.begin("ota", false)) {
    otaPrefs.putUChar("status", otaResult.status);
    otaPrefs.putString("from", otaResult.fromVersion);
    otaPrefs.putString("to", otaResult.toVersion);
    otaPrefs.putString("msg", otaResult.message);
    otaPrefs.putUInt("boot", otaResult.bootCountAtSave);
    otaPrefs.end();
  }

  if (status == OTA_RES_FAIL) {
    logEvent("OTA_FAILED", otaResult.message);
  } else if (status == OTA_RES_SUCCESS) {
    logEvent("OTA_SUCCESS", otaResult.toVersion);
  }
}

void loadOtaResult() {
  otaResult.status = OTA_RES_NONE;
  otaResult.fromVersion[0] = '\0';
  otaResult.toVersion[0] = '\0';
  otaResult.message[0] = '\0';
  otaResult.bootCountAtSave = 0;

  if (!otaPrefs.begin("ota", true)) {
    return;
  }
  otaResult.status = otaPrefs.getUChar("status", OTA_RES_NONE);
  String from = otaPrefs.getString("from", "");
  String to = otaPrefs.getString("to", "");
  String msg = otaPrefs.getString("msg", "");
  otaResult.bootCountAtSave = otaPrefs.getUInt("boot", 0);
  otaPrefs.end();

  strncpy(otaResult.fromVersion, from.c_str(), sizeof(otaResult.fromVersion) - 1);
  strncpy(otaResult.toVersion, to.c_str(), sizeof(otaResult.toVersion) - 1);
  strncpy(otaResult.message, msg.c_str(), sizeof(otaResult.message) - 1);

  // PENDING без живого слота PENDING_VERIFY — загрузка оборвалась и слот не переключился.
  // Если слот ждёт подтверждения, это первая загрузка новой прошивки: ошибкой не помечаем.
  if (otaResult.status == OTA_RES_PENDING) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t otaState;
    bool awaitingConfirm = running &&
      esp_ota_get_state_partition(running, &otaState) == ESP_OK &&
      otaState == ESP_OTA_IMG_PENDING_VERIFY;
    if (!awaitingConfirm) {
      saveOtaResult(OTA_RES_FAIL,
                    otaResult.fromVersion,
                    otaResult.toVersion,
                    "Прервано во время обновления");
      KLog.println("[Update] PENDING → FAIL after reboot");
    } else {
      KLog.println("[Update] PENDING, ждём подтверждения слота");
    }
  }

  KLog.print("[Update] Loaded OTA result status=");
  KLog.println(otaResult.status);
}

void clearOtaResult() {
  otaResult.status = OTA_RES_NONE;
  otaResult.fromVersion[0] = '\0';
  otaResult.toVersion[0] = '\0';
  otaResult.message[0] = '\0';
  otaResult.bootCountAtSave = 0;
  if (otaPrefs.begin("ota", false)) {
    otaPrefs.clear();
    otaPrefs.end();
  }
}

void handleUpdateAck() {
  clearOtaResult();
  DynamicJsonDocument doc(128);
  doc["success"] = true;
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// Only a complete numeric version is accepted; HTML/error responses are not versions.
bool isNewerVersion(const String& remote, const String& current) {
  OtaVersion r,c;
  return parseOtaVersion(remote.c_str(),r) && parseOtaVersion(current.c_str(),c)
    && compareOtaVersion(r,c)>0;
}

void reconcileOtaResult(const char* remoteVersion) {
  if (millis() < 30000UL || updateProgress.isUpdating) return;
  if (otaResult.status != OTA_RES_FAIL && otaResult.status != OTA_RES_PENDING) return;
  if (!otaAttemptSuperseded(FIRMWARE_VERSION,otaResult.fromVersion,otaResult.toVersion)) return;
  const esp_partition_t* running=esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (!running) return;
  esp_err_t err=esp_ota_get_state_partition(running,&state);
  if (err==ESP_OK && state!=ESP_OTA_IMG_VALID && state!=ESP_OTA_IMG_UNDEFINED && state!=ESP_OTA_IMG_NEW) return;
  if (err!=ESP_OK && err!=ESP_ERR_NOT_FOUND) return;
  if (!(pumpState || pump2State || (!circuit1Enabled && !circuit2Enabled))) return;
  // Stock bootloaders without rollback can leave a healthy OTA slot in NEW.
  if (err==ESP_OK && state==ESP_OTA_IMG_NEW &&
      esp_ota_mark_app_valid_cancel_rollback()!=ESP_OK) return;
  String from=otaResult.fromVersion;
  String target=otaResult.toVersion;
  logEvent("OTA_RECONCILED", (String("target=")+target+" running="+FIRMWARE_VERSION+
    " github="+(remoteVersion ? remoteVersion : "not checked")).c_str());
  saveOtaResult(OTA_RES_SUCCESS,from.c_str(),FIRMWARE_VERSION,
                "Версия установлена; прежняя ошибка обновления устранена");
}

// Отдельный namespace: clearOtaResult() чистит "ota" и не должен стирать этот флаг.
void rememberSpiffsPending(const String& ver) {
  Preferences spiffsPrefs;
  if (spiffsPrefs.begin("otafs", false)) {
    spiffsPrefs.putString("spiffs", ver);
    spiffsPrefs.end();
  }
}

void clearSpiffsPending() {
  Preferences spiffsPrefs;
  if (spiffsPrefs.begin("otafs", false)) {
    spiffsPrefs.remove("spiffs");
    spiffsPrefs.end();
  }
}

// Подтверждение OTA: локальное здоровье котла. Wi-Fi/VPS НЕ обязательны.
// Любая перезагрузка до mark_valid откатывает слот (verifyRollbackLater=true).
void confirmOtaIfHealthy() {
  static bool decided = false;
  static bool announced = false;
  static bool healthLogged = false;
  static unsigned long pendingSince = 0;
  if (decided) return;

  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t otaState;
  if (!running || esp_ota_get_state_partition(running, &otaState) != ESP_OK) {
    decided = true;
    return;
  }
  if (otaState != ESP_OTA_IMG_PENDING_VERIFY) {
    decided = true;
    return;
  }

  if (!announced) {
    otaSerialLine("[OTA] New firmware detected");
    otaSerialLine("[OTA] Pending verification");
    logEvent("OTA", "PENDING_VERIFY");
    announced = true;
    pendingSince = millis();
  }

  // Дать bootEnergize / stagger насосов и EEPROM закончиться (~8 с).
  if (millis() - pendingSince < 8000UL) {
    return;
  }

  const bool wifiOk = (WiFi.status() == WL_CONNECTED) && (WiFi.localIP() != IPAddress((uint32_t)0));
  const bool bothCircuitsOff = !circuit1Enabled && !circuit2Enabled;
  const bool outputsOk = pumpState || pump2State || bothCircuitsOff;

  if (!outputsOk) {
    // Ждём логику насосов/контуров; Wi-Fi не требуется.
    if (millis() - pendingSince < 45000UL) {
      return;
    }
    otaSerialLine("[OTA] Health check started");
    otaSerialLine(wifiOk
                     ? "[OTA] WiFi status: connected (informational)"
                     : "[OTA] WiFi status: offline (not required for confirm)");
    {
      char line[96];
      snprintf(line, sizeof(line), "[OTA] Outputs: pump1=%d pump2=%d c1=%d c2=%d",
               pumpState ? 1 : 0, pump2State ? 1 : 0,
               circuit1Enabled ? 1 : 0, circuit2Enabled ? 1 : 0);
      otaSerialLine(line);
    }
    otaSerialLine("[OTA] VERIFY FAILED: reason=outputs_not_ready");
    logEvent("OTA", "VERIFY FAILED outputs");
    saveOtaResult(OTA_RES_FAIL, otaResult.fromVersion, FIRMWARE_VERSION,
                  "VERIFY FAILED: reason=outputs_not_ready");
    decided = true;
    esp_ota_mark_app_invalid_rollback_and_reboot();
    return;
  }

  if (!healthLogged) {
    otaSerialLine("[OTA] Health check started");
    {
      char line[96];
      if (wifiOk) {
        snprintf(line, sizeof(line), "[OTA] WiFi status: connected %s", WiFi.localIP().toString().c_str());
      } else if (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA) {
        snprintf(line, sizeof(line), "[OTA] WiFi status: AP mode (not required for confirm)");
      } else {
        snprintf(line, sizeof(line), "[OTA] WiFi status: offline (not required for confirm)");
      }
      otaSerialLine(line);
    }
    {
      int n1 = (int)sensors1.getDeviceCount();
      int n2 = (int)sensors2.getDeviceCount();
      char line[80];
      if (n1 + n2 > 0) {
        snprintf(line, sizeof(line), "[OTA] Sensors: ok bus1=%d bus2=%d", n1, n2);
      } else {
        snprintf(line, sizeof(line), "[OTA] Sensors: missing (non-blocking)");
      }
      otaSerialLine(line);
    }
    {
      char line[96];
      snprintf(line, sizeof(line), "[OTA] Outputs: pump1=%d pump2=%d c1=%d c2=%d",
               pumpState ? 1 : 0, pump2State ? 1 : 0,
               circuit1Enabled ? 1 : 0, circuit2Enabled ? 1 : 0);
      otaSerialLine(line);
    }
    otaSerialLine("[OTA] Watchdog: ok (loop running)");
    healthLogged = true;
  }

  if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
    otaSerialLine("[OTA] Health check PASSED");
    otaSerialLine("[OTA] Firmware marked valid");
    logEvent("OTA", wifiOk ? "подтверждена" : "подтверждена без Wi-Fi");
    saveOtaResult(OTA_RES_SUCCESS, otaResult.fromVersion, FIRMWARE_VERSION,
                  wifiOk ? "Подтверждена (локально + Wi-Fi)" : "Подтверждена локально без Wi-Fi");
    decided = true;
  } else {
    otaSerialLine("[OTA] VERIFY FAILED: reason=esp_ota_mark_app_valid_failed");
    logEvent("OTA", "VERIFY FAILED mark_valid");
    saveOtaResult(OTA_RES_FAIL, otaResult.fromVersion, FIRMWARE_VERSION,
                  "VERIFY FAILED: reason=esp_ota_mark_app_valid_failed");
    decided = true;
  }
}

bool downloadSpiffsFromGithub() {
  OtaSafeSession safeSession;
  WiFiClientSecure client;
  HTTPClient http;
  client.setInsecure();
  client.setTimeout(30000);
  if (!http.begin(client, GITHUB_SPIFFS_URL)) {
    return false;
  }
  http.setTimeout(30000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  int httpCode = http.GET();
  if (httpCode != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  int contentLength = http.getSize();
  if (contentLength <= 0 || contentLength > 0x160000) {
    http.end();
    return false;
  }
  if (!Update.begin(contentLength, U_SPIFFS)) {
    http.end();
    return false;
  }
  WiFiClient* stream = http.getStreamPtr();
  size_t written = 0;
  uint8_t buff[512];
  unsigned long lastDataTime = millis();
  const unsigned long DATA_TIMEOUT = 60000;
  while (http.connected() && written < (size_t)contentLength) {
    esp_task_wdt_reset();
    size_t available = stream->available();
    if (available) {
      int c = stream->readBytes(buff, available > sizeof(buff) ? sizeof(buff) : available);
      if (c > 0) {
        if (Update.write(buff, c) != (size_t)c) {
          Update.abort();
          http.end();
          return false;
        }
        written += (size_t)c;
        lastDataTime = millis();
      }
    } else {
      unsigned long now = millis();
      unsigned long timeSinceData = (now >= lastDataTime) ? (now - lastDataTime) : (ULONG_MAX - lastDataTime + now);
      if (timeSinceData > DATA_TIMEOUT) {
        Update.abort();
        http.end();
        return false;
      }
      delay(10);
    }
    yield();
  }
  http.end();
  if (written < (size_t)contentLength) {
    Update.abort();
    return false;
  }
  return Update.end();
}

// Один раз после подтверждения приложения. Сбой SPIFFS флаг снимает и отопление не блокирует.
void servicePendingSpiffs() {
  static bool done = false;
  if (done) return;
  if (millis() < 20000UL) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (updateProgress.isUpdating) return;

  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t otaState;
  if (running && esp_ota_get_state_partition(running, &otaState) == ESP_OK &&
      otaState == ESP_OTA_IMG_PENDING_VERIFY) {
    return;
  }

  Preferences spiffsPrefs;
  if (!spiffsPrefs.begin("otafs", true)) {
    done = true;
    return;
  }
  String ver = spiffsPrefs.getString("spiffs", "");
  spiffsPrefs.end();
  if (ver.length() == 0 || ver != String(FIRMWARE_VERSION)) {
    if (ver.length() > 0) clearSpiffsPending();
    done = true;
    return;
  }

  // Web UI is embedded in the application. An unrelated GitHub spiffs.bin
  // must not overwrite the local journal/history after this firmware update.
  clearSpiffsPending();
  logEvent("OTA", "SPIFFS сохранён: веб встроен в прошивку");
  done = true;
}

// 0 = ещё не проверяли, 1 = есть новее, 2 = уже актуальная, 3 = ошибка связи
static int gUpdateCheckKind = 0;

// Проверка обновлений через GitHub
String checkForUpdates() {
  gUpdateCheckKind = 3; // Reset previous successful check before any failure path.
  // Проверяем WiFi соединение
  if (WiFi.status() != WL_CONNECTED) {
    KLog.println("[Update] ERROR: WiFi not connected!");
    KLog.print("[Update] WiFi status: ");
    KLog.println(WiFi.status());
    gUpdateCheckKind = 3;
    return "";
  }
  
  KLog.print("[Update] WiFi connected. IP: ");
  KLog.println(WiFi.localIP());
  KLog.print("[Update] Checking for updates from: ");
  KLog.println(GITHUB_VERSION_URL);
  
  WiFiClientSecure client;
  HTTPClient http;
  
  // Настройка клиента для HTTPS
  client.setInsecure();  // Отключаем проверку сертификата
  client.setHandshakeTimeout(5);
  
  // Пробуем подключиться
  KLog.println("[Update] Initializing HTTP client...");
  bool beginResult = http.begin(client, String(GITHUB_VERSION_URL) + "?check=" + String(esp_random(), HEX) + String(millis()));
  
  if (!beginResult) {
    KLog.println("[Update] ERROR: http.begin() returned false");
    KLog.println("[Update] Possible causes:");
    KLog.println("[Update]   - DNS resolution failed");
    KLog.println("[Update]   - Invalid URL");
    KLog.println("[Update]   - Memory issue");
    gUpdateCheckKind = 3;
    return "";
  }
  
  KLog.println("[Update] HTTP client initialized successfully");
  
  http.setConnectTimeout(3500);
  http.setTimeout(4000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.addHeader("User-Agent", "ESP32-Kotel/1.0");
  http.addHeader("Accept", "text/plain");
  http.addHeader("Cache-Control", "no-cache");
  
  KLog.println("[Update] Sending GET request...");
  unsigned long startTime = millis();
  int httpCode = http.GET();
  unsigned long elapsed = millis() - startTime;
  
  KLog.print("[Update] Request completed in ");
  KLog.print(elapsed);
  KLog.println(" ms");
  KLog.print("[Update] HTTP response code: ");
  KLog.println(httpCode);
  
  if (httpCode == HTTP_CODE_OK) {
    KLog.println("[Update] Reading response body...");
    String version = http.getString();
    version.trim();
    
    KLog.print("[Update] Received version string (length=");
    KLog.print(version.length());
    KLog.print("): ");
    KLog.println(version);
    
    // Проверяем, что версия не пустая
    if (version.length() == 0) {
      KLog.println("[Update] WARNING: Received empty version string");
      http.end();
      gUpdateCheckKind = 3;
      return "";
    }
    
    OtaVersion parsed;
    if (!parseOtaVersion(version.c_str(), parsed)) {
      logEvent("OTA_CHECK", "invalid GitHub version");
      http.end();
      gUpdateCheckKind = 3;
      return "";
    }
    reconcileOtaResult(version.c_str());

    // Только строго более новая версия. Иначе GitHub 4.2.42 предлагается поверх 4.2.43.
    if (isNewerVersion(version, String(FIRMWARE_VERSION))) {
      KLog.print("[Update] ✓ New version available: ");
      KLog.print(version);
      KLog.print(" (current: ");
      KLog.print(FIRMWARE_VERSION);
      KLog.println(")");
      http.end();
      gUpdateCheckKind = 1;
      return version;  // Есть новая версия
    } else {
      KLog.println("[Update] ✓ Already on latest version");
      gUpdateCheckKind = 2;
    }
  } else {
    KLog.print("[Update] ✗ ERROR: HTTP code ");
    KLog.println(httpCode);
    
    if (httpCode < 0) {
      KLog.print("[Update] Error code: ");
      KLog.print(httpCode);
      KLog.print(" - ");
      String errorStr = http.errorToString(httpCode);
      KLog.println(errorStr);
      
      // Дополнительная диагностика для распространенных ошибок
      if (httpCode == HTTPC_ERROR_CONNECTION_REFUSED) {
        KLog.println("[Update] Connection refused - server may be down");
      } else if (httpCode == HTTPC_ERROR_SEND_HEADER_FAILED) {
        KLog.println("[Update] Failed to send header");
      } else if (httpCode == HTTPC_ERROR_SEND_PAYLOAD_FAILED) {
        KLog.println("[Update] Failed to send payload");
      } else if (httpCode == HTTPC_ERROR_NOT_CONNECTED) {
        KLog.println("[Update] Not connected to server");
      } else if (httpCode == HTTPC_ERROR_CONNECTION_LOST) {
        KLog.println("[Update] Connection lost");
      } else if (httpCode == HTTPC_ERROR_NO_STREAM) {
        KLog.println("[Update] No stream available");
      } else if (httpCode == HTTPC_ERROR_NO_HTTP_SERVER) {
        KLog.println("[Update] No HTTP server");
      } else if (httpCode == HTTPC_ERROR_TOO_LESS_RAM) {
        KLog.println("[Update] Not enough RAM");
      } else if (httpCode == HTTPC_ERROR_ENCODING) {
        KLog.println("[Update] Transfer encoding error");
      } else if (httpCode == HTTPC_ERROR_STREAM_WRITE) {
        KLog.println("[Update] Stream write error");
      } else if (httpCode == HTTPC_ERROR_READ_TIMEOUT) {
        KLog.println("[Update] Read timeout");
      }
    } else {
      // Получаем тело ответа для диагностики
      String errorBody = http.getString();
      KLog.print("[Update] Response body: ");
      KLog.println(errorBody.substring(0, 200));  // Первые 200 символов
    }
  }
  
  http.end();
  KLog.println("[Update] HTTP connection closed");
  if (gUpdateCheckKind != 2) gUpdateCheckKind = 3;
  return "";  // Нет обновлений или ошибка
}

// Загрузка и установка обновления (прошивка и SPIFFS)
bool downloadAndInstallUpdate(String version) {
  OtaSafeSession safeSession;
  WiFiClientSecure client;
  HTTPClient http;
  
  KLog.println("[Update] Starting update download...");
  if (!isNewerVersion(version, String(FIRMWARE_VERSION))) {
    updateProgress.isUpdating = false;
    updateProgress.message = "Отказ: версия не новее";
    saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
    return false;
  }
  saveOtaResult(OTA_RES_PENDING, FIRMWARE_VERSION, version.c_str(), "Идёт обновление...");
  
  // Инициализация прогресса обновления
  updateProgress.isUpdating = true;
  updateProgress.stage = "firmware";
  updateProgress.percent = 0;
  updateProgress.message = "Загрузка прошивки...";
  updateProgress.startTime = millis();
  
  // Watchdog не снимаем: обрыв загрузки должен перезагрузить старую прошивку, а не зависнуть.
  
  // Отключаем проверку сертификата для упрощения
  client.setInsecure();
  client.setTimeout(30000);
  
  bool success = true;
  
  // 1. Загружаем прошивку
  KLog.println("[Update] Step 1: Downloading firmware...");
  if (!http.begin(client, String(GITHUB_FIRMWARE_URL) + "?version=" + version)) {
    KLog.println("[Update] Failed to connect to GitHub for firmware");
    updateProgress.message = "Нет связи с GitHub";
    saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
    return false;
  }
  
  http.setTimeout(30000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  
  int httpCode = http.GET();
  
  if (httpCode == HTTP_CODE_OK) {
    int contentLength = http.getSize();
    KLog.print("[Update] Firmware size: ");
    KLog.print(contentLength);
    KLog.println(" bytes");
    
    if (contentLength > 0) {
#ifndef KOTEL_OTA_MAX_BYTES
#define KOTEL_OTA_MAX_BYTES 1310720
#endif
      if (contentLength > (int)KOTEL_OTA_MAX_BYTES) {
        KLog.println("[Update] Firmware too large for OTA partition");
        updateProgress.message = "Прошивка больше OTA-слота";
        saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
        http.end();
        return false;
      }
      // Начинаем обновление прошивки
      if (!Update.begin(contentLength, U_FLASH)) {
        KLog.println("[Update] Not enough space to begin firmware OTA");
        updateProgress.message = "Недостаточно места во flash";
        saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
        http.end();
        return false;
      }
      
      // Инициализируем информацию о размере файла
      updateProgress.totalBytes = contentLength;
      updateProgress.bytesDownloaded = 0;
      
      // Загружаем прошивку по частям
      WiFiClient* stream = http.getStreamPtr();
      size_t written = 0;
      uint8_t buff[512] = { 0 };  // Увеличен буфер с 128 до 512 байт для ускорения
      unsigned long lastProgressUpdate = 0;
      unsigned long lastDataTime = millis();  // Время последнего получения данных
      const unsigned long DATA_TIMEOUT = 60000;  // 60 секунд таймаут без данных
      
      KLog.println("[Update] Starting firmware download...");
      
      while (http.connected() && (written < contentLength)) {
        esp_task_wdt_reset();
        size_t available = stream->available();
        
        if (available) {
          int c = stream->readBytes(buff, ((available > sizeof(buff)) ? sizeof(buff) : available));
          if (c > 0) {
            size_t writtenBytes = Update.write(buff, c);
            if (writtenBytes != c) {
              KLog.print("[Update] ERROR: Write mismatch! Expected ");
              KLog.print(c);
              KLog.print(", wrote ");
              KLog.println(writtenBytes);
              Update.abort();
              updateProgress.message = "Ошибка записи прошивки";
              saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
              http.end();
              return false;
            }
            written += c;
            updateProgress.bytesDownloaded = written;
            lastDataTime = millis();  // Обновляем время получения данных
            
            // Прогресс на дисплее (каждые 5% или каждую секунду)
            unsigned long now = millis();
            int percent = (written * 100) / contentLength;
            
            // Вычисляем скорость загрузки
            if (updateProgress.startTime > 0 && written > 0) {
              unsigned long elapsed = now - updateProgress.startTime;
              if (elapsed > 0) {
                updateProgress.speedKBps = (written / 1024.0) / (elapsed / 1000.0);
              }
            }
            
            // Обновляем глобальный прогресс (каждую секунду или при изменении на 1%)
            if (now - lastProgressUpdate > 1000 || percent != updateProgress.percent) {
              updateProgress.percent = percent;
              updateProgress.stage = "firmware";
              updateProgress.message = "Загрузка прошивки...";
              
              if (percent % 5 == 0 || lastProgressUpdate == 0) {
                u8g2.clearBuffer();
                u8g2.setFont(u8g2_font_ncenB10_tr);
                u8g2.drawStr(0, 20, "FW Download...");
                char progressStr[20];
                snprintf(progressStr, sizeof(progressStr), "%d%%", percent);
                u8g2.drawStr(0, 40, progressStr);
                u8g2.sendBuffer();
                lastProgressUpdate = now;
                KLog.print("[Update] Firmware progress: ");
                KLog.print(percent);
                KLog.print("% (");
                KLog.print(written);
                KLog.print("/");
                KLog.print(contentLength);
                KLog.print(" bytes, ");
                KLog.print(updateProgress.speedKBps, 1);
                KLog.println(" KB/s)");
              }
            }
          }
        } else {
          // Проверка таймаута: если долго нет данных, прерываем
          unsigned long now = millis();
          unsigned long timeSinceData = (now >= lastDataTime) ? (now - lastDataTime) : (ULONG_MAX - lastDataTime + now);
          
          if (timeSinceData > DATA_TIMEOUT) {
            KLog.println("[Update] ERROR: Timeout waiting for data! Connection may be lost.");
            KLog.print("[Update] Last data received ");
            KLog.print(timeSinceData / 1000);
            KLog.println(" seconds ago");
            Update.abort();  // Отменяем обновление
            updateProgress.message = "Таймаут загрузки прошивки";
            saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
            http.end();
            return false;
          }
        }
        
        yield();  // Даём другим задачам поработать
      }
      
      // Проверка: загружены ли все данные?
      if (written < contentLength) {
        KLog.print("[Update] ERROR: Download incomplete! Expected ");
        KLog.print(contentLength);
        KLog.print(" bytes, got ");
        KLog.print(written);
        KLog.println(" bytes");
        Update.abort();  // Отменяем обновление
        updateProgress.message = "Загрузка прошивки неполная";
        saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
        http.end();
        return false;
      }
      
      KLog.println("[Update] Firmware download complete, finalizing...");
      KLog.print("[Update] Total bytes written: ");
      KLog.println(written);
      
      if (!Update.end()) {
        KLog.println("[Update] Firmware update failed during finalization!");
        KLog.print("[Update] Error: ");
        KLog.println(Update.errorString());
        updateProgress.message = String("Финал прошивки: ") + Update.errorString();
        saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
        http.end();
        return false;
      }
      
      KLog.println("[Update] Firmware update complete!");
    } else {
      KLog.println("[Update] Empty firmware");
      updateProgress.message = "Пустой файл прошивки";
      success = false;
    }
  } else {
    KLog.print("[Update] Error downloading firmware: ");
    KLog.println(httpCode);
    success = false;
  }
  
  http.end();
  
  if (!success) {
    updateProgress.isUpdating = false;
    if (updateProgress.message.length() == 0) {
      updateProgress.message = "Ошибка обновления";
    }
    saveOtaResult(OTA_RES_FAIL, FIRMWARE_VERSION, version.c_str(), updateProgress.message.c_str());
    return false;
  }

  // Слот уже переключён Update.end(), но образ ещё PENDING_VERIFY.
  // SPIFFS качаем только после того, как новая прошивка подтвердит Wi-Fi и насосы.
  rememberSpiffsPending(version);
  saveOtaResult(OTA_RES_PENDING, FIRMWARE_VERSION, version.c_str(), "Записано, ждём подтверждения");
  updateProgress.percent = 100;
  updateProgress.message = "Прошивка записана, перезагрузка...";
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB10_tr);
  u8g2.drawStr(0, 30, "FW saved");
  u8g2.sendBuffer();
  delay(500);
  return true;
}

// API: Проверка обновлений
void handleUpdateCheck() {
  server.sendHeader("Cache-Control", "no-store");
  KLog.println("[Update] API: Update check requested");
  
  // Проверяем WiFi
  if (WiFi.status() != WL_CONNECTED) {
    KLog.println("[Update] API: WiFi not connected");
    DynamicJsonDocument doc(256);
    doc["currentVersion"] = FIRMWARE_VERSION;
    doc["latestVersion"] = nullptr;
    doc["updateAvailable"] = false;
    doc["error"] = "WiFi not connected";
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
    return;
  }
  
  String latestVersion = checkForUpdates();
  
  DynamicJsonDocument doc(512);
  doc["currentVersion"] = FIRMWARE_VERSION;
  if (gUpdateCheckKind == 3) doc["latestVersion"] = nullptr;
  else doc["latestVersion"] = latestVersion.length() > 0 ? latestVersion : String(FIRMWARE_VERSION);
  doc["updateAvailable"] = (latestVersion.length() > 0);
  
  // Пустой ответ при уже актуальной версии — не ошибка. Ошибка только если проверка не удалась.
  if (latestVersion.length() == 0 && gUpdateCheckKind == 3) {
    doc["error"] = "Could not check for updates. Check serial output for details.";
    doc["wifiStatus"] = (WiFi.status() == WL_CONNECTED) ? "connected" : "disconnected";
  }
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
  KLog.println("[Update] API: Response sent");
}

// API: Установка обновления
void handleUpdateInstall() {
  OtaSafeSession safeSession;
  String latestVersion = checkForUpdates();
  
  if (latestVersion.length() == 0) {
    server.send(400, "application/json", "{\"error\":\"No update available\"}");
    return;
  }
  
  // Инициализируем прогресс перед началом обновления
  updateProgress.isUpdating = true;
  updateProgress.stage = "firmware";
  updateProgress.percent = 0;
  updateProgress.message = "Начало обновления...";
  updateProgress.startTime = millis();
  
  server.send(200, "application/json", "{\"success\":true,\"message\":\"Update started\"}");
  
  // Небольшая задержка перед началом загрузки
  delay(1000);
  
  if (downloadAndInstallUpdate(latestVersion)) {
    KLog.println("[Update] Update successful, rebooting...");
    delay(2000);
    ESP.restart();
  } else {
    KLog.println("[Update] Update failed!");
    updateProgress.isUpdating = false;
    if (updateProgress.message.length() == 0) {
      updateProgress.message = "Ошибка обновления";
    }
    // saveOtaResult уже вызван внутри downloadAndInstallUpdate
  }
}

// API: Получение прогресса обновления
void handleUpdateProgress() {
  DynamicJsonDocument doc(512);
  doc["isUpdating"] = updateProgress.isUpdating;
  doc["stage"] = updateProgress.stage;
  doc["percent"] = updateProgress.percent;
  doc["message"] = updateProgress.message;
  doc["bytesDownloaded"] = updateProgress.bytesDownloaded;
  doc["totalBytes"] = updateProgress.totalBytes;
  doc["speedKBps"] = updateProgress.speedKBps;
  
  if (updateProgress.isUpdating && updateProgress.startTime > 0) {
    unsigned long elapsed = millis() - updateProgress.startTime;
    doc["elapsedSeconds"] = elapsed / 1000;
  }
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Настройки обновлений - GET
void handleUpdateSettingsGet() {
  DynamicJsonDocument doc(256);
  doc["autoCheckEnabled"] = updateSettings.autoCheckEnabled;
  doc["checkInterval"] = updateSettings.checkInterval / 3600000;  // Конвертируем в часы
  doc["lastCheckTime"] = updateSettings.lastCheckTime;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Настройки обновлений - POST
void handleUpdateSettingsPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(256);
    deserializeJson(doc, server.arg("plain"));
    
    if (doc.containsKey("autoCheckEnabled")) updateSettings.autoCheckEnabled = doc["autoCheckEnabled"];
    if (doc.containsKey("checkInterval")) {
      int hours = doc["checkInterval"];
      updateSettings.checkInterval = hours * 3600000;  // Конвертируем в миллисекунды
    }
    
    saveUpdateSettingsToEEPROM();
    
    server.send(200, "application/json", "{\"success\":true}");
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// API: Настройки VPS-туннеля - GET
void handleTunnelSettingsGet() {
  DynamicJsonDocument doc(512);
  doc["enabled"] = tunnelSettings.enabled;
  doc["vpsHost"] = tunnelSettings.vpsHost;
  doc["vpsPort"] = tunnelSettings.vpsPort;
  doc["authToken"] = tunnelSettings.authToken;
  doc["remotePort"] = tunnelSettings.remotePort;
  doc["localTargetPort"] = tunnelSettings.localTargetPort;
  doc["publicUrl"] = tunnelSettings.publicUrl;
  doc["tunnelName"] = tunnelSettings.tunnelName;

  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Настройки VPS-туннеля - POST
void handleTunnelSettingsPost() {
  if (!server.hasArg("plain")) {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
    return;
  }

  DynamicJsonDocument doc(512);
  if (deserializeJson(doc, server.arg("plain")) != DeserializationError::Ok) {
    server.send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
    return;
  }

  if (doc.containsKey("enabled")) tunnelSettings.enabled = doc["enabled"];
  if (doc.containsKey("vpsHost")) tunnelSettings.vpsHost = doc["vpsHost"].as<String>();
  if (doc.containsKey("vpsPort")) {
    int v = doc["vpsPort"];
    if (v > 0 && v <= 65535) tunnelSettings.vpsPort = v;
  }
  if (doc.containsKey("authToken")) tunnelSettings.authToken = doc["authToken"].as<String>();
  if (doc.containsKey("remotePort")) {
    int v = doc["remotePort"];
    if (v > 0 && v <= 65535) tunnelSettings.remotePort = v;
  }
  if (doc.containsKey("localTargetPort")) {
    int v = doc["localTargetPort"];
    if (v > 0 && v <= 65535) tunnelSettings.localTargetPort = v;
  }
  if (doc.containsKey("publicUrl")) tunnelSettings.publicUrl = doc["publicUrl"].as<String>();
  if (doc.containsKey("tunnelName")) tunnelSettings.tunnelName = doc["tunnelName"].as<String>();

  saveUpdateSettingsToEEPROM();
  server.send(200, "application/json", "{\"success\":true}");
}

// API: Генерация конфигурации FRP-клиента для ПК в локальной сети с ESP
void handleTunnelFrpcConfig() {
  if (!tunnelSettings.enabled) {
    server.send(400, "application/json", "{\"error\":\"Tunnel is disabled\"}");
    return;
  }
  if (tunnelSettings.vpsHost.length() == 0) {
    server.send(400, "application/json", "{\"error\":\"vpsHost is required\"}");
    return;
  }

  String cfg = buildFrpcConfig();
  server.send(200, "text/plain", cfg);
}

// API: Системная информация
void handleSystemInfo() {
  DynamicJsonDocument doc(512);
  doc["version"] = FIRMWARE_VERSION;
  doc["ip"] = WiFi.localIP().toString();
  doc["mac"] = WiFi.macAddress();
  
  unsigned long uptime = millis() / 1000;
  unsigned long hours = uptime / 3600;
  unsigned long minutes = (uptime % 3600) / 60;
  unsigned long seconds = uptime % 60;
  doc["uptime"] = String(hours) + "ч " + String(minutes) + "м " + String(seconds) + "с";
  
  doc["freeMem"] = String(ESP.getFreeHeap() / 1024) + " KB";
  
  // Добавляем счетчик перезагрузок и причину
  doc["bootCount"] = bootCount;
  doc["resetReason"] = lastResetReason;
  
  // Добавляем время NTP
  if (ntpSettings.enabled && timeClient.isTimeSet()) {
    doc["time"] = getFormattedTime();
    doc["date"] = getFormattedDate();
    doc["ntpSynced"] = true;
  } else {
    doc["time"] = "--:--:--";
    doc["date"] = "--.--.----";
    doc["ntpSynced"] = false;
  }
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Получение информации о таймерах
void handleTimers() {
  unsigned long now = millis();
  DynamicJsonDocument doc(4096);
  JsonArray timers = doc.createNestedArray("timers");
  
  // Функция для форматирования времени
  auto formatTime = [](unsigned long ms) -> String {
    if (ms == 0) return "N/A";
    unsigned long seconds = ms / 1000;
    unsigned long minutes = seconds / 60;
    unsigned long hours = minutes / 60;
    seconds = seconds % 60;
    minutes = minutes % 60;
    if (hours > 0) {
      return String(hours) + "ч " + String(minutes) + "м " + String(seconds) + "с";
    } else if (minutes > 0) {
      return String(minutes) + "м " + String(seconds) + "с";
    } else {
      return String(seconds) + "с";
    }
  };
  
  // Функция для вычисления прошедшего времени
  auto getElapsed = [now](unsigned long startTime) -> unsigned long {
    if (startTime == 0) return 0;
    if (now >= startTime) return now - startTime;
    return ULONG_MAX - startTime + now;
  };
  
  // Таймеры работы вентилятора
  JsonObject timer1 = timers.createNestedObject();
  timer1["name"] = "fanStartTime";
  timer1["active"] = (fanStartTime > 0 && fanState);
  timer1["value"] = fanStartTime > 0 ? formatTime(getElapsed(fanStartTime)) : "N/A";
  timer1["description"] = "Время работы вентилятора (с момента включения)";
  
  // Таймер разогрева
  JsonObject timer2 = timers.createNestedObject();
  timer2["name"] = "heatingStartTime";
  timer2["active"] = (heatingStartTime > 0);
  timer2["value"] = heatingStartTime > 0 ? formatTime(getElapsed(heatingStartTime)) : "N/A";
  timer2["description"] = "Время начала разогрева (для проверки таймаута)";
  
  // Таймер подброса угля
  JsonObject timer3 = timers.createNestedObject();
  timer3["name"] = "coalFeedingStartTime";
  timer3["active"] = (coalFeedingStartTime > 0 && coalFeedingActive);
  timer3["value"] = coalFeedingStartTime > 0 ? formatTime(getElapsed(coalFeedingStartTime)) : "N/A";
  timer3["description"] = "Время начала подброса угля (длительность: 10 минут)";
  
  // Таймер розжига
  JsonObject timer4 = timers.createNestedObject();
  timer4["name"] = "ignitionStartTime";
  timer4["active"] = (ignitionStartTime > 0 && ignitionInProgress);
  timer4["value"] = ignitionStartTime > 0 ? formatTime(getElapsed(ignitionStartTime)) : "N/A";
  timer4["description"] = "Время начала розжига (таймаут: 10-20 минут)";
  
  // Таймер сброса датчиков
  JsonObject timer5 = timers.createNestedObject();
  timer5["name"] = "sensorsResetStartTime";
  timer5["active"] = (sensorsResetStartTime > 0 && sensorsResetPending);
  timer5["value"] = sensorsResetStartTime > 0 ? formatTime(getElapsed(sensorsResetStartTime)) : "N/A";
  timer5["description"] = "Время начала ожидания сброса датчиков (задержка: 3 секунды)";
  
  // Таймер ручного управления
  JsonObject timer6 = timers.createNestedObject();
  timer6["name"] = "lastManualControlTime";
  timer6["active"] = (lastManualControlTime > 0);
  timer6["value"] = lastManualControlTime > 0 ? formatTime(getElapsed(lastManualControlTime)) : "N/A";
  timer6["description"] = "Время последнего ручного управления (таймаут: 2 минуты)";
  
  // Таймер изменения настроек авто
  JsonObject timer7 = timers.createNestedObject();
  timer7["name"] = "lastAutoSettingsChange";
  timer7["active"] = (lastAutoSettingsChange > 0);
  timer7["value"] = lastAutoSettingsChange > 0 ? formatTime(getElapsed(lastAutoSettingsChange)) : "N/A";
  timer7["description"] = "Время последнего изменения настроек авто (для сохранения в EEPROM)";
  
  // Таймер обновления температуры дома
  JsonObject timer8 = timers.createNestedObject();
  timer8["name"] = "lastHomeTempUpdate";
  timer8["active"] = (lastHomeTempUpdate > 0);
  timer8["value"] = lastHomeTempUpdate > 0 ? formatTime(getElapsed(lastHomeTempUpdate)) : "N/A";
  timer8["description"] = "Время последнего обновления температуры дома (таймаут: 5 минут)";
  
  // Таймер обнаружения датчиков
  JsonObject timer9 = timers.createNestedObject();
  timer9["name"] = "lastSensorsDetectedTime";
  timer9["active"] = (lastSensorsDetectedTime > 0);
  timer9["value"] = lastSensorsDetectedTime > 0 ? formatTime(getElapsed(lastSensorsDetectedTime)) : "N/A";
  timer9["description"] = "Время последнего успешного обнаружения датчиков (таймаут: 60 секунд)";
  
  // Таймеры валидных показаний датчиков
  JsonObject timer10 = timers.createNestedObject();
  timer10["name"] = "lastValidSupplyTempTime";
  timer10["active"] = (lastValidSupplyTempTime > 0);
  timer10["value"] = lastValidSupplyTempTime > 0 ? formatTime(getElapsed(lastValidSupplyTempTime)) : "N/A";
  timer10["description"] = "Время последнего валидного показания подачи (таймаут: 60 секунд)";
  
  JsonObject timer11 = timers.createNestedObject();
  timer11["name"] = "lastValidReturnTempTime";
  timer11["active"] = (lastValidReturnTempTime > 0);
  timer11["value"] = lastValidReturnTempTime > 0 ? formatTime(getElapsed(lastValidReturnTempTime)) : "N/A";
  timer11["description"] = "Время последнего валидного показания обратки (таймаут: 60 секунд)";
  
  JsonObject timer12 = timers.createNestedObject();
  timer12["name"] = "lastValidBoilerTempTime";
  timer12["active"] = (lastValidBoilerTempTime > 0);
  timer12["value"] = lastValidBoilerTempTime > 0 ? formatTime(getElapsed(lastValidBoilerTempTime)) : "N/A";
  timer12["description"] = "Время последнего валидного показания котельной (таймаут: 60 секунд)";
  
  JsonObject timer13 = timers.createNestedObject();
  timer13["name"] = "lastValidOutdoorTempTime";
  timer13["active"] = (lastValidOutdoorTempTime > 0);
  timer13["value"] = lastValidOutdoorTempTime > 0 ? formatTime(getElapsed(lastValidOutdoorTempTime)) : "N/A";
  timer13["description"] = "Время последнего валидного показания улицы (таймаут: 60 секунд)";
  
  // Таймер запроса температуры
  JsonObject timer14 = timers.createNestedObject();
  timer14["name"] = "tempRequestTime";
  timer14["active"] = (tempRequestTime > 0 && tempRequestPending);
  timer14["value"] = tempRequestTime > 0 ? formatTime(getElapsed(tempRequestTime)) : "N/A";
  timer14["description"] = "Время запроса температуры (задержка конвертации: 800 мс)";
  
  // Таймер последнего запуска насоса
  JsonObject timer15 = timers.createNestedObject();
  timer15["name"] = "lastPumpRunTime";
  timer15["active"] = (lastPumpRunTime > 0);
  timer15["value"] = lastPumpRunTime > 0 ? formatTime(getElapsed(lastPumpRunTime)) : "N/A";
  timer15["description"] = "Время последнего запуска насоса (для защиты от застоя)";
  
  // Таймер проверки прогорания угля
  JsonObject timer16 = timers.createNestedObject();
  timer16["name"] = "coalBurnedCheckStart";
  timer16["active"] = (coalBurnedCheckStart > 0);
  timer16["value"] = coalBurnedCheckStart > 0 ? formatTime(getElapsed(coalBurnedCheckStart)) : "N/A";
  timer16["description"] = "Время начала отслеживания падения температуры (для определения прогорания угля)";
  
  // Таймер сканирования WiFi
  JsonObject timer17 = timers.createNestedObject();
  timer17["name"] = "wifiScanStartTime";
  timer17["active"] = (wifiScanStartTime > 0);
  timer17["value"] = wifiScanStartTime > 0 ? formatTime(getElapsed(wifiScanStartTime)) : "N/A";
  timer17["description"] = "Время начала сканирования WiFi (таймаут: 10 секунд)";
  
  // Таймер последнего переключения вентилятора
  JsonObject timer18 = timers.createNestedObject();
  timer18["name"] = "lastFanToggleTime";
  timer18["active"] = (lastFanToggleTime > 0);
  timer18["value"] = lastFanToggleTime > 0 ? formatTime(getElapsed(lastFanToggleTime)) : "N/A";
  timer18["description"] = "Время последнего переключения вентилятора (минимальный интервал: 10 секунд)";
  
  // Таймер запланированной перезагрузки
  JsonObject timer19 = timers.createNestedObject();
  timer19["name"] = "pendingRebootTime";
  timer19["active"] = (pendingRebootTime > 0 && now < pendingRebootTime);
  if (pendingRebootTime > 0) {
    unsigned long remaining = (pendingRebootTime > now) ? (pendingRebootTime - now) : 0;
    timer19["value"] = remaining > 0 ? formatTime(remaining) : "N/A";
  } else {
    timer19["value"] = "N/A";
  }
  timer19["description"] = "Время запланированной перезагрузки (оставшееся время)";
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Получение настроек NTP
void handleNTPSettingsGet() {
  DynamicJsonDocument doc(256);
  doc["enabled"] = ntpSettings.enabled;
  doc["server"] = ntpSettings.server;
  doc["timezone"] = ntpSettings.timezone;
  doc["updateInterval"] = ntpSettings.updateInterval;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Сохранение настроек NTP
void handleNTPSettingsPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(256);
    DeserializationError error = deserializeJson(doc, server.arg("plain"));
    
    if (error) {
      server.send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
      return;
    }
    
    bool settingsChanged = false;
    
    if (doc.containsKey("enabled")) {
      bool newEnabled = doc["enabled"];
      if (ntpSettings.enabled != newEnabled) {
        ntpSettings.enabled = newEnabled;
        settingsChanged = true;
      }
    }
    if (doc.containsKey("server")) {
      String newServer = doc["server"].as<String>();
      // Проверяем, что сервер не пустой
      if (newServer.length() > 0 && ntpSettings.server != newServer) {
        ntpSettings.server = newServer;
        settingsChanged = true;
      } else if (newServer.length() == 0) {
        // Если сервер пустой, используем значение по умолчанию
        ntpSettings.server = "ru.pool.ntp.org";
        settingsChanged = true;
      }
    }
    if (doc.containsKey("timezone")) {
      int newTimezone = doc["timezone"];
      if (ntpSettings.timezone != newTimezone) {
        ntpSettings.timezone = newTimezone;
        settingsChanged = true;
      }
    }
    if (doc.containsKey("updateInterval")) {
      int newInterval = doc["updateInterval"];
      if (ntpSettings.updateInterval != newInterval) {
        ntpSettings.updateInterval = newInterval;
        settingsChanged = true;
      }
    }
    
    // Сохраняем в EEPROM всегда (даже если не было изменений, чтобы убедиться что настройки сохранены)
    saveNTPSettingsToEEPROM();
    
    // Переинициализация NTP с новыми настройками
    if (ntpSettings.enabled) setupNTP();
    else timeClient.end();
    
    DynamicJsonDocument responseDoc(128);
    responseDoc["success"] = true;
    String response;
    serializeJson(responseDoc, response);
    server.send(200, "application/json", response);
  } else {
    server.send(400, "application/json", "{\"error\":\"Invalid request\"}");
  }
}

// API: Получение текущего времени
void handleNTPTime() {
  DynamicJsonDocument doc(256);
  doc["time"] = getFormattedTime();
  doc["date"] = getFormattedDate();
  doc["enabled"] = ntpSettings.enabled;
  doc["synced"] = (ntpSettings.enabled && timeClient.isTimeSet());
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Получение настроек ML
void handleMLSettingsGet() {
  DynamicJsonDocument doc(256);
  doc["enabled"] = mlSettings.enabled;
  doc["publishInterval"] = mlSettings.publishInterval;
  
  String response;
  serializeJson(doc, response);
  server.send(200, "application/json", response);
}

// API: Сохранение настроек ML
void handleMLSettingsPost() {
  if (server.hasArg("plain")) {
    DynamicJsonDocument doc(256);
    DeserializationError error = deserializeJson(doc, server.arg("plain"));
    
    if (error) {
      server.send(400, "application/json", "{\"error\":\"Invalid JSON\"}");
      return;
    }
    
    bool settingsChanged = false;
    
    if (doc.containsKey("enabled")) {
      bool newEnabled = doc["enabled"];
      if (mlSettings.enabled != newEnabled) {
        mlSettings.enabled = newEnabled;
        settingsChanged = true;
      }
    }
    if (doc.containsKey("publishInterval")) {
      int newInterval = doc["publishInterval"];
      if (newInterval >= 5 && newInterval <= 300) {  // Валидация: от 5 до 300 секунд
        if (mlSettings.publishInterval != newInterval) {
          mlSettings.publishInterval = newInterval;
          settingsChanged = true;
        }
      } else {
        server.send(400, "application/json", "{\"error\":\"Invalid interval (5-300 seconds)\"}");
        return;
      }
    }
    
    // Сохраняем в EEPROM только если были изменения
    if (settingsChanged) {
      saveMLSettingsToEEPROM();
      KLog.print(mlSettings.enabled);
    }
    
    DynamicJsonDocument responseDoc(128);
    responseDoc["success"] = true;
    responseDoc["enabled"] = mlSettings.enabled;
    responseDoc["publishInterval"] = mlSettings.publishInterval;
    String response;
    serializeJson(responseDoc, response);
    server.send(200, "application/json", response);
  } else {
    server.send(400, "application/json", "{\"error\":\"No data\"}");
  }
}

// Инициализация OTA (Over The Air обновление)
#ifndef KOTEL_IDE_OTA_PASSWORD
#define KOTEL_IDE_OTA_PASSWORD ""
#endif
void setupOTA() {
  // IDE upload is optional; GitHub/HTTP OTA remains available without a shared password.
  if (strlen(KOTEL_IDE_OTA_PASSWORD) == 0) return;
  // Генерация уникального hostname на основе MAC адреса
  String hostname = "KotelESP32_" + WiFi.macAddress();
  hostname.replace(":", "");
  
  ArduinoOTA.setHostname(hostname.c_str());
  ArduinoOTA.setPassword(KOTEL_IDE_OTA_PASSWORD);  // Пароль для OTA обновления
  
  // Обработчик начала обновления
  ArduinoOTA.onStart([]() {
    beginOtaSafeMode();
    String type;
    if (ArduinoOTA.getCommand() == U_FLASH) {
      type = "sketch";
    } else { // U_SPIFFS
      type = "filesystem";
    }
    
    // Обновление дисплея
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_ncenB14_tr);
    u8g2.drawStr(0, 30, "OTA Update...");
    u8g2.sendBuffer();
  });
  
  // Обработчик завершения обновления
  ArduinoOTA.onEnd([]() {
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_ncenB14_tr);
    u8g2.drawStr(0, 30, "OTA Done!");
    u8g2.sendBuffer();
  });
  
  // Обработчик прогресса обновления
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    esp_task_wdt_reset();
    int percent = (progress / (total / 100));
    
    // Обновление дисплея с прогрессом
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_ncenB10_tr);
    u8g2.drawStr(0, 20, "OTA Update");
    char progressStr[20];
    snprintf(progressStr, sizeof(progressStr), "%d%%", percent);
    u8g2.drawStr(0, 40, progressStr);
    
    // Прогресс-бар
    int barWidth = (percent * 100) / 100;
    u8g2.drawBox(0, 50, barWidth, 8);
    u8g2.sendBuffer();
  });
  
  // Обработчик ошибок
  ArduinoOTA.onError([](ota_error_t error) {
    endOtaSafeMode();
    // Ошибка OTA (отображается на дисплее)
    
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_ncenB10_tr);
    u8g2.drawStr(0, 30, "OTA Error!");
    u8g2.sendBuffer();
  });
  
  // Запуск OTA
  ArduinoOTA.begin();
  
  // OTA готов к обновлению
}

// API: Перезагрузка
void handleReboot() {
  server.send(200, "application/json", "{\"success\":true}");
  // Неблокирующая перезагрузка
  pendingRebootTime = millis() + 500;
}

// API: Управление подбросом угля
void handleEncoderLock() {
  server.sendHeader("Cache-Control", "no-store");
  if (server.method() == HTTP_POST) {
    DynamicJsonDocument request(128);
    if (deserializeJson(request, server.arg("plain")) || !request["locked"].is<bool>()) {
      server.send(400, "application/json", "{\"error\":\"locked must be boolean\"}"); return;
    }
    bool desired = request["locked"].as<bool>();
    if (desired != encoderLocked) {
      if (!writeSettingsJson("encoder", desired ? "{\"locked\":true}" : "{\"locked\":false}")) {
        server.send(500, "application/json", "{\"error\":\"save failed\"}"); return;
      }
      portENTER_CRITICAL(&encoderMux);
      encoderLocked = desired;
      encoderPosition = 0; encoderQuarterSteps = 0;
      lastEncoderState = (digitalRead(PIN_ENCODER_CLK) << 1) | digitalRead(PIN_ENCODER_DT);
      encoderActivity = millis();
      portEXIT_CRITICAL(&encoderMux);
      ++encoderResetGeneration;
      logEvent("ENCODER", desired ? "locked web" : "unlocked web");
    }
  }
  server.send(200, "application/json", encoderLocked ? "{\"locked\":true}" : "{\"locked\":false}");
}

void handleCoalFeeding() {
  if (server.method() == HTTP_POST) {
    // Переключение подброса угля
    if (coalFeedingActive) {
      stopCoalFeeding();
    } else {
      startCoalFeeding();
    }
    
    DynamicJsonDocument doc(200);
    doc["success"] = true;
    doc["coalFeeding"] = coalFeedingActive;
    doc["remaining"] = getCoalFeedingRemainingSeconds();
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
  } else if (server.method() == HTTP_GET) {
    // Получение статуса подброса угля
    DynamicJsonDocument doc(200);
    doc["coalFeeding"] = coalFeedingActive;
    doc["remaining"] = getCoalFeedingRemainingSeconds();
    String response;
    serializeJson(doc, response);
    server.send(200, "application/json", response);
  } else {
    server.send(405, "application/json", "{\"error\":\"Method not allowed\"}");
  }
}

char bootPrevStage[16] = "boot";

void setup() {
  // Сохранить этап до bootEnergize: тот вызов перезаписывает RTC-метку
  strncpy(bootPrevStage, rtcLoopStage, sizeof(bootPrevStage) - 1);
  bootPrevStage[sizeof(bootPrevStage) - 1] = '\0';
  // Насосы раньше Serial, Wi-Fi и любой паузы. На время сброса реле и так отпущено.
  bootEnergizePumps();
  Serial.begin(115200);

  // Инициализация Watchdog Timer для обнаружения зависаний
  // Таймаут: 150 секунд. Защита от зависания остаётся включённой.
  esp_task_wdt_init(150, true);  // 150 секунд; panic/restart retained
  esp_task_wdt_add(NULL);  // Добавляем текущую задачу (loop) в watchdog
  {
    unsigned long warmup = millis();
    while (millis() - warmup < 500) {
      servicePumpBootWindow();
      yield();
    }
  }
  
  KLog.println("[DIAG] Watchdog timer initialized (120s timeout)");
  KLog.print("[DIAG] Free heap at startup: ");
  KLog.print(ESP.getFreeHeap());
  KLog.println(" bytes");
  
  // Минимальный вывод при старте - только энкодер для отладки
  
  // Инициализация пинов реле
  pinMode(PIN_RELAY_FAN, OUTPUT);
  pinMode(PIN_RELAY_PUMP, OUTPUT);
  pinMode(PIN_RELAY_PUMP2, OUTPUT);
  pinMode(PIN_RELAY_SENSORS, OUTPUT);
  // Насосы уже включены в bootEnergizePumps(). Здесь их не гасим.
  digitalWrite(PIN_RELAY_FAN, LOW);
  // Реле датчиков по умолчанию включено (питание датчиков)
  sensorsRelayState = true;
  digitalWrite(PIN_RELAY_SENSORS, HIGH);
  sensorPowerChanged();
  lastSensorsDetectedTime = millis();  // Инициализируем время обнаружения при старте
  // Инициализируем время валидных показаний при старте
  unsigned long startupTime = millis();
  lastValidSupplyTempTime = startupTime;
  lastValidReturnTempTime = startupTime;
  lastValidBoilerTempTime = startupTime;
  lastValidOutdoorTempTime = startupTime;
  
  // Инициализация энкодера
  pinMode(PIN_ENCODER_CLK, INPUT_PULLUP);
  pinMode(PIN_ENCODER_DT, INPUT_PULLUP);
  pinMode(PIN_ENCODER_SW, INPUT_PULLUP);
  
  // Читаем начальное состояние и устанавливаем как валидное
  int initialClk = digitalRead(PIN_ENCODER_CLK);
  int initialDt = digitalRead(PIN_ENCODER_DT);
  lastEncoderState = (initialClk << 1) | initialDt;
  lastValidEncoderState = lastEncoderState;
  
  // Keep the ISR locked until the persisted choice has been loaded.
  encoderActivity = millis();
  // Настройка прерывания для энкодера (на оба пина)
  // Используем CHANGE для отслеживания всех изменений
  attachInterrupt(digitalPinToInterrupt(PIN_ENCODER_CLK), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_ENCODER_DT), encoderISR, CHANGE);
  
  // Инициализация встроенного светодиода
  pinMode(PIN_LED_BUILTIN, OUTPUT);
  digitalWrite(PIN_LED_BUILTIN, LOW);  // Выключаем по умолчанию
  
  // Инициализация I2C для OLED (если нужно явно указать пины)
  Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
  
  // Инициализация OLED дисплея (SSD1306, адрес 0x3C)
  u8g2.begin();
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB14_tr);
  u8g2.drawStr(0, 30, "Loading...");
  u8g2.setFont(u8g2_font_6x10_tr);
  u8g2.drawStr(0, 50, "by Pavel    v" FIRMWARE_VERSION);
  u8g2.sendBuffer();
  
  // Инициализация датчиков температуры DS18B20 (две шины)
  sensors1.begin();
  sensors1.setResolution(12);  // 12 бит = 0.0625°C точность
  sensors1.setWaitForConversion(false);  // Неблокирующий режим
  
  sensors2.begin();
  sensors2.setResolution(12);  // 12 бит = 0.0625°C точность
  sensors2.setWaitForConversion(false);  // Неблокирующий режим
  
  // SPIFFS до журнала событий и startup (events.log на файловой системе)
  esp_task_wdt_reset();
  if (!SPIFFS.begin(false)) {
    KLog.println("[ОШИБКА] SPIFFS не смонтирован!");
  } else {
    loadEventLogFromSpiffs();
    loadChartFromSpiffs();
  }

  // Migrate all JSON sections before legacy counters can overwrite overlapping data.
  initializeSettingsStore();
  // 4.2.60 starts unlocked. Subsequent explicit locks survive OTA and reboot.
  SettingsFileHeader lockHeaders[2] = {};
  String lockValues[2];
  int slot = newestSettingsSlot("encoder", lockHeaders, lockValues);
  bool locked = slot >= 0 ? lockValues[slot] != "{\"locked\":false}" :
      (SPIFFS.exists(settingsSlotPath("encoder", 0).c_str()) ||
       SPIFFS.exists(settingsSlotPath("encoder", 1).c_str()) || !SPIFFS.totalBytes());
  portENTER_CRITICAL(&encoderMux);
  encoderLocked = locked;
  encoderPosition = encoderQuarterSteps = 0;
  encoderActivity = millis();
  portEXIT_CRITICAL(&encoderMux);
  
  // Загрузка счетчика перезагрузок и получение причины перезагрузки
  loadBootCountFromEEPROM();
  bootCount++;
  saveBootCountToEEPROM();
  
  // Получение причины перезагрузки
  lastResetReason = getResetReasonString();
  KLog.print("[Boot] Reset reason: ");
  KLog.println(lastResetReason);
  KLog.print("[Boot] Boot count: ");
  KLog.println(bootCount);
  // После WDT/паники/просадки насосы не откладываем: циркуляция важнее паузы на пусковой ток.
  pumpOutputsHoldUntilMs = 0;
  KLog.print("[Boot] Прошлый этап цикла: ");
  KLog.println(rtcLoopStage);
  
  // Загрузка настроек из EEPROM
  loadAutoSettingsFromEEPROM();
  char setpointBootDetails[50];
  snprintf(setpointBootDetails, sizeof(setpointBootDetails), "BOOT set=%.1fC dirty=%d", setpoint, autoSettingsDirty);
  logEvent("SETPOINT", setpointBootDetails);
  loadMqttSettingsFromEEPROM();
  loadSensorMappingFromEEPROM();
  loadSystemEnabledFromEEPROM();
  loadWiFiSettingsFromEEPROM();
  loadNTPSettingsFromEEPROM();
  loadComfortSettingsFromEEPROM();
  loadWorkModeFromEEPROM();
  loadBootLogFromEEPROM();
  loadFanStatsFromEEPROM();
  loadOtaResult();
  
  if (settingsStoreError) logEvent("SETTINGS_ERROR", "NVS: ошибка хранения");
  if (settingsMigrationRejected) {
    char message[48];
    snprintf(message, sizeof(message), "Legacy rejected: %u", settingsMigrationRejected);
    logEvent("SETTINGS_MIGRATE", message);
  }

  // Определение состояния системы при запуске (всегда рабочий режим после питания)
  determineSystemStateOnStartup();
  
  loadRelaySettingsFromEEPROM();
  applyBootCircuitsFromSettings();
  noteLoopStage("eeprom");

  char bootDetails[49];
  snprintf(bootDetails, sizeof(bootDetails), "reason=%s #%lu @%s", lastResetReason.c_str(), (unsigned long)bootCount, bootPrevStage);
  logEvent("BOOT", bootDetails);
  {
    char bootHeap[48];
    snprintf(bootHeap, sizeof(bootHeap), "heap=%lu", (unsigned long)ESP.getFreeHeap());
    logEvent("BOOT", bootHeap);
  }
  
  if (eventLogDirty && !eventLogSaveError) saveEventLogToSpiffs();

  // Start heating control even when the network is unavailable.
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
      Serial.printf("[WiFi] disconnect reason=%u\n", info.wifi_sta_disconnected.reason);
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP)
      Serial.printf("[WiFi] IP=%s RSSI=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
  });
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("kotel");
  wifiKeepRadioAwake();
  if (wifiSettings.primarySSID.length() == 0) {
    wifiSettings.primarySSID = wifiManager.getWiFiSSID();
    wifiSettings.primaryPassword = wifiManager.getWiFiPass();
  }
  if (!wifiSettings.primarySSID.length() && !wifiSettings.backupSSID.length()) {
    // The existing controller web UI serves settings on this commissioning AP.
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP("KotelAP", "kotel12345");
    Serial.println("[BOOT] configuration AP started");
  } else {
    startWifiAttempt(!wifiSettings.primarySSID.length() && wifiSettings.useBackup);
  }
  Serial.println("[BOOT] WiFi started asynchronously");
  
  // Определение режима WiFi (STA или AP)
  bool isAPMode = (WiFi.getMode() == WIFI_AP || WiFi.getMode() == WIFI_AP_STA);
  
  // WiFi подключен (информация доступна через веб-интерфейс)
  
  // Инициализация mDNS для доступа по kotel.local (только в режиме STA)
  if (!isAPMode) {
    // Установка hostname для WiFi
    WiFi.setHostname("kotel");
    
    // Инициализация mDNS
    if (MDNS.begin("kotel")) {
      KLog.println("[mDNS] mDNS responder started: kotel.local");
      // HTTP + отдельный тип _kotel._tcp для быстрого NSD на планшете
      MDNS.addService("http", "tcp", 80);
      MDNS.addService("kotel", "tcp", 80);
      MDNS.addServiceTxt("http", "tcp", "fw", FIRMWARE_VERSION);
      MDNS.addServiceTxt("kotel", "tcp", "fw", FIRMWARE_VERSION);
      MDNS.addServiceTxt("kotel", "tcp", "path", "/");
    } else {
      KLog.println("[mDNS] Error setting up mDNS responder!");
    }

    // UDP-маяк для обнаружения панелью за <1–2 с (порт 4210)
    if (discoveryUDP.begin(DISCOVERY_UDP_PORT)) {
      discoveryUdpReady = true;
      KLog.println("[Discovery] UDP beacon on port 4210");
    } else {
      discoveryUdpReady = false;
      KLog.println("[Discovery] UDP beacon bind failed");
    }
  }
  
  setupNTP();

  // Загрузка настроек ML
  loadMLSettingsFromEEPROM();
  loadRelaySettingsFromEEPROM();
  loadUpdateSettingsFromEEPROM();
  
  // Инициализация OTA (Over The Air обновление) - работает в обоих режимах
  setupOTA();
  
  // OTA инициализирован
  
  // Настройка веб-сервера
  server.on("/", handleWebInterface);
  server.on("/api/fs/index", HTTP_POST, []() {
    size_t sz = 0;
    File f = SPIFFS.open("/index.html.gz", "r");
    if (f) { sz = f.size(); f.close(); }
    if (sz == 0) {
      f = SPIFFS.open("/index.html", "r");
      if (f) { sz = f.size(); f.close(); }
    }
    if (sz > 0) {
      server.sendHeader("Location", "/");
      server.send(303, "text/plain", "OK " + String(sz));
    } else {
      server.send(500, "text/plain", "Upload failed (empty)");
    }
  }, handleSpiffsIndexUpload);
  
  // OTA обновление через веб-интерфейс
  server.on("/update", HTTP_POST, []() {
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain", (Update.hasError()) ? "FAIL" : "OK");
    if (!Update.hasError()) ESP.restart();
    endOtaSafeMode();
  }, []() {
    HTTPUpload& upload = server.upload();
    if (upload.status == UPLOAD_FILE_START) {
      beginOtaSafeMode();
      esp_task_wdt_reset();
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
        Update.printError(Serial);
      }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      esp_task_wdt_reset();
      if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
        Update.printError(Serial);
      }
    } else if (upload.status == UPLOAD_FILE_END) {
      if (Update.end(true)) {
      } else {
        Update.printError(Serial);
      }
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
      Update.abort();
      endOtaSafeMode();
    }
  });
  
  // API endpoints
  server.on("/api/encoder/lock", HTTP_GET, handleEncoderLock);
  server.on("/api/encoder/lock", HTTP_POST, handleEncoderLock);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/history", HTTP_GET, handleHistory);
  server.on("/api/diagnostics", HTTP_GET, handleDiagnostics);
  server.on("/api/setpoint", HTTP_POST, handleSetpoint);
  server.on("/api/control", HTTP_POST, handleControl);
  server.on("/api/system/enable", HTTP_POST, handleSystemControl);
  server.on("/api/system/reset", HTTP_POST, handleSystemReset);
  server.on("/api/settings/relay", HTTP_GET, handleRelaySettingsGet);
  server.on("/api/settings/relay", HTTP_POST, handleRelaySettingsPost);
  server.on("/api/circuits", HTTP_GET, handleCircuits);
  server.on("/api/circuits", HTTP_POST, handleCircuits);
  server.on("/api/settings/auto", HTTP_GET, handleAutoSettingsGet);
  server.on("/api/settings/auto", HTTP_POST, handleAutoSettingsPost);
  server.on("/api/system/mode", HTTP_GET, handleWorkModeGet);
  server.on("/api/system/mode", HTTP_POST, handleWorkModePost);
  server.on("/api/system/ignition", HTTP_POST, handleIgnition);
  server.on("/api/settings/comfort", HTTP_GET, handleComfortSettingsGet);
  server.on("/api/settings/comfort", HTTP_POST, handleComfortSettingsPost);
  server.on("/api/settings/mqtt", HTTP_GET, handleMqttSettingsGet);
  server.on("/api/settings/mqtt", HTTP_POST, handleMqttSettingsPost);
  server.on("/api/mqtt/test", HTTP_POST, handleMqttTest);
  server.on("/api/wifi/info", HTTP_GET, handleWiFiInfo);
  server.on("/api/wifi/settings", HTTP_GET, handleWiFiSettingsGet);
  server.on("/api/wifi/settings", HTTP_POST, handleWiFiSettingsPost);
  server.on("/api/wifi/signal", HTTP_GET, handleWiFiSignalStrength);
  server.on("/api/wifi/scan", HTTP_GET, handleWiFiScan);
  server.on("/api/wifi/scan/results", HTTP_GET, handleWiFiScanResults);
  server.on("/api/wifi/reset", HTTP_POST, handleWiFiReset);
  server.on("/api/ml/settings", HTTP_GET, handleMLSettingsGet);
  server.on("/api/ml/settings", HTTP_POST, handleMLSettingsPost);
  server.on("/api/ntp/settings", HTTP_GET, handleNTPSettingsGet);
  server.on("/api/ntp/settings", HTTP_POST, handleNTPSettingsPost);
  server.on("/api/ntp/time", HTTP_GET, handleNTPTime);
  server.on("/api/sensors/scan", HTTP_POST, handleSensorsScan);
  server.on("/api/sensors/mapping", HTTP_GET, handleSensorsMappingGet);
  server.on("/api/sensors/mapping", HTTP_POST, handleSensorsMappingPost);
  server.on("/api/system/info", HTTP_GET, handleSystemInfo);
  server.on("/api/system/reboot", HTTP_POST, handleReboot);
  server.on("/api/system/bootcount/reset", HTTP_POST, handleBootCountReset);
  server.on("/api/system/log", HTTP_GET, handleBootLog);
  server.on("/api/events", HTTP_GET, handleEventsGet);
  server.on("/events.txt", HTTP_GET, handleEventsTxt);
  server.on("/api/events/clear", HTTP_POST, handleEventsClear);
  server.on("/api/system/timers", HTTP_GET, handleTimers);
  server.on("/api/coalFeeding", HTTP_GET, handleCoalFeeding);
  server.on("/api/coalFeeding", HTTP_POST, handleCoalFeeding);
  server.on("/api/update/check", HTTP_GET, handleUpdateCheck);
  server.on("/api/update/install", HTTP_POST, handleUpdateInstall);
  server.on("/api/update/progress", HTTP_GET, handleUpdateProgress);
  server.on("/api/update/ack", HTTP_POST, handleUpdateAck);
  server.on("/api/update/settings", HTTP_GET, handleUpdateSettingsGet);
  server.on("/api/update/settings", HTTP_POST, handleUpdateSettingsPost);
  server.on("/api/tunnel/settings", HTTP_GET, handleTunnelSettingsGet);
  server.on("/api/tunnel/settings", HTTP_POST, handleTunnelSettingsPost);
  server.on("/api/tunnel/frpc-config", HTTP_GET, handleTunnelFrpcConfig);
  
  // Обработчик для всех несуществующих путей (404)
  server.onNotFound([]() {
    server.send(404, "text/plain", "Not Found");
  });
  
  server.begin();
  
  // Подключение к MQTT (неблокирующее - будет выполнено в loop)
  // Не вызываем mqttConnect() здесь, чтобы не блокировать запуск
  
  // Первоначальное обновление дисплея
  updateDisplay();
  Serial.println("[BOOT] Controller ready");
  noteLoopStage("ready");
  confirmOtaIfHealthy();
}

void loop() {
  // Измерение времени начала выполнения loop() для вычисления загрузки CPU
  loopStartTime = micros();
  uint32_t phaseAt = millis(), longestMs = 0;
  const char* longest = "loop";
  auto phaseDone = [&](const char* name) {
    const uint32_t stamp = millis();
    const uint32_t elapsed = stamp - phaseAt;
    if (elapsed > longestMs) { longestMs = elapsed; longest = name; }
    phaseAt = stamp;
  };
  
  // Единая переменная времени для всего цикла (защита от переполнения millis())
  unsigned long now = millis();
  serviceSupplyGuard(now);
  
  // Watchdog timer - сбрасываем каждый цикл для обнаружения зависаний
  esp_task_wdt_reset();
  handleEncoder();
  now = millis();
  if (controlElapsed(millis(), encoderActivity) >= 2200UL) serviceAutoSettingsSave();  // Before potentially slow network operations.
  confirmOtaIfHealthy();
  servicePendingSpiffs();
  serviceWifiLink(now);
  static uint32_t lastSerialStatus = 0;
  if (uint32_t(now - lastSerialStatus) >= 10000UL) {
    lastSerialStatus = now;
    Serial.printf("[LIVE] %lu wifi=%d ip=%s rssi=%d mqtt=%d temp=%.2f valid=%d fan=%d pumps=%d,%d\n",
                  now / 1000, WiFi.status(), WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                  mqttClient.connected(), supplyTemp, supplyAvailable(), fanState, pumpState, pump2State);
  }
  
  // Heartbeat - счетчик итераций loop() для диагностики
  static unsigned long heartbeatCounter = 0;
  static unsigned long lastHeartbeatLog = 0;
  heartbeatCounter++;
  
  // Логирование heartbeat каждые 10000 итераций (примерно раз в минуту при нормальной работе)
  if (heartbeatCounter % 10000 == 0) {
    unsigned long heartbeatElapsed = (now >= lastHeartbeatLog) ? (now - lastHeartbeatLog) : (ULONG_MAX - lastHeartbeatLog + now);
    if (heartbeatElapsed > 0) {
      KLog.print("[DIAG] Heartbeat #");
      KLog.print(heartbeatCounter);
      KLog.print(" | Free heap: ");
      KLog.print(ESP.getFreeHeap());
      KLog.print(" bytes | Min free: ");
      KLog.print(ESP.getMinFreeHeap());
      KLog.print(" bytes | Uptime: ");
      KLog.print(now / 1000);
      KLog.println(" sec");
    }
    lastHeartbeatLog = now;
  }
  
  // Обработка OTA обновлений (должен быть первым)
  ArduinoOTA.handle();
  reconcileOtaResult();
  
  // mDNS обновляется автоматически, не требует явного вызова update()

  // UDP discovery beacon: KOTELESP;<ip>;80;<version> → broadcast :4210
  if (discoveryUdpReady && WiFi.status() == WL_CONNECTED) {
    unsigned long beaconElapsed = (lastDiscoveryBeacon == 0) ? DISCOVERY_BEACON_INTERVAL_MS :
      ((now >= lastDiscoveryBeacon) ? (now - lastDiscoveryBeacon) :
       (ULONG_MAX - lastDiscoveryBeacon + now));
    if (beaconElapsed >= DISCOVERY_BEACON_INTERVAL_MS) {
      lastDiscoveryBeacon = now;
      IPAddress ip = WiFi.localIP();
      IPAddress bcast(ip[0], ip[1], ip[2], 255);
      char msg[96];
      snprintf(msg, sizeof(msg), "KOTELESP;%u.%u.%u.%u;80;%s",
               ip[0], ip[1], ip[2], ip[3], FIRMWARE_VERSION);
      if (discoveryUDP.beginPacket(bcast, DISCOVERY_UDP_PORT)) {
        discoveryUDP.print(msg);
        discoveryUDP.endPacket();
      }
    }
  }
  
  phaseDone("startup");
  noteLoopStage("http");
  server.handleClient();
  phaseDone("http");
  now = millis();
  serviceSupplyGuard(now);
  
  handleEncoder();
  const bool encoderQuiet = controlElapsed(millis(), encoderActivity) >= 2500UL &&
                            digitalRead(PIN_ENCODER_SW) == HIGH;
  if (encoderQuiet && eventLogDirty && uint32_t(millis() - lastEventLogFlush) >=
                       (eventLogSaveError ? 30000UL : 5000UL)) {
    saveEventLogToSpiffs();
  }
  phaseDone("journal");
  handleEncoder();
  if (encoderQuiet) serviceChart(millis());
  
  phaseDone("chart");
  // Автоматическая проверка обновлений
  if (updateSettings.autoCheckEnabled && WiFi.status() == WL_CONNECTED) {
    unsigned long timeSinceLastCheck = (updateSettings.lastCheckTime == 0) ? ULONG_MAX :
      ((now >= updateSettings.lastCheckTime) ? (now - updateSettings.lastCheckTime) : 
       (ULONG_MAX - updateSettings.lastCheckTime + now));
    
    if (timeSinceLastCheck >= updateSettings.checkInterval) {
      KLog.println("[Update] Auto-checking for updates...");
      String latestVersion = checkForUpdates();
      updateSettings.lastCheckTime = now;
      saveUpdateSettingsToEEPROM();
      
      if (latestVersion.length() > 0) {
        KLog.print("[Update] New version available: ");
        KLog.println(latestVersion);
        // Можно добавить уведомление через MQTT или просто логировать
      }
    }
  }
  
  phaseDone("update");
  handleEncoder();
  now = millis();
  auto& lookup = brokerLookup;
  if (lookup.pending && xSemaphoreTake(lookup.ready, 0) == pdTRUE) {
    lookup.pending = false;
    if (lookup.ok && mqttSettings.enabled && WiFi.status() == WL_CONNECTED &&
        mqttSettings.server == lookup.host && !mqttClient.connected()) {
      mqttConnect(&lookup.address);
    }
  }
  // Обработка MQTT (неблокирующая)
  if (mqttSettings.enabled && WiFi.status() == WL_CONNECTED) {
    static bool mqttWasConnected = false;
    if (!mqttClient.connected()) {
      if (mqttWasConnected) {
        static uint16_t mqttDropCount = 0;
        mqttDropCount++;
        char drop[40];
        snprintf(drop, sizeof(drop), "обрыв %u rssi=%d", mqttDropCount, WiFi.RSSI());
        logEvent("MQTT_DISCONNECT", drop);
        mqttWasConnected = false;
      }
      static unsigned long lastReconnect = 0;
      // Защита от переполнения millis()
      if (!lookup.pending && uint32_t(now - lastReconnect) > 10000UL) {
        lastReconnect = now;
        if (!lookup.ready) lookup.ready = xSemaphoreCreateBinary();
        if (lookup.ready && mqttSettings.server.length() < sizeof(lookup.host)) {
          mqttSettings.server.toCharArray(lookup.host, sizeof(lookup.host));
          lookup.pending = xTaskCreate(resolveBroker, "mqttDNS", 4096, nullptr, 1, nullptr) == pdPASS;
        }
      }
    } else {
      mqttWasConnected = true;
      // loop() не должен блокировать, но ограничим время
      mqttClient.loop();
      // Публикация статуса системы после обработки входящих команд (не из callback)
      if (systemEnabledMqttPending) {
        publishSystemEnabledMqtt();
      }
      if (circuitsMqttPending) {
        publishCircuitsMqtt();
      }
      if (setpointMqttPending && uint32_t(millis() - lastEncoderRotation) >= 220UL) {
        setpointMqttPending = false;
        if (mqttClient.connected()) {
          String topic = mqttSettings.prefix + "/setpoint";
          mqttClient.publish(topic.c_str(), String(setpoint, 1).c_str(), false);
          String simpleTopic = mqttSettings.prefix + "/simple/setpoint";
          mqttClient.publish(simpleTopic.c_str(), String(setpoint, 1).c_str(), false);
        }
      }
    }
  }

  static bool previousFrost = false;
  bool frostNow = outdoorForcesPumps();
  if (previousFrost != frostNow) {
    previousFrost = frostNow;
    circuitsMqttPending = true;
  }
  processPumpStagger(now);

  if (pumpCircuitApplyPending) {
    pumpCircuitApplyPending = false;
    esp_task_wdt_reset();
    applyPumpCircuitOutputs(pumpCircuitApplyDemand, pumpCircuitApplyForceSafety);
  }

  // EEPROM.commit вне mqttCallback — иначе зависание TCP/MQTT
  if (relaySettingsSavePending) {
    relaySettingsSavePending = false;
    saveRelaySettingsToEEPROM();
  }
  
  // Периодический вывод IP адреса убран - только энкодер для отладки
  
  handleEncoder();
  // Публикация простых топиков MQTT (каждые 10 секунд, только если подключен)
  static unsigned long lastSimpleMqtt = 0;
  if (mqttSettings.enabled && mqttClient.connected() && 
      (now - lastSimpleMqtt > (unsigned long)(mqttSettings.tempInterval * 1000) || now < lastSimpleMqtt)) {
    lastSimpleMqtt = now;
    publishMqttSimple();
  }
  
  // Обработка автоматического включения реле датчиков после ручного сброса (через MQTT/веб)
  if (sensorsResetPending && !sensorsAutoResetInProgress) {
    unsigned long elapsed = (now >= sensorsResetStartTime) ? (now - sensorsResetStartTime) : (ULONG_MAX - sensorsResetStartTime + now);
    if (elapsed >= SENSORS_RESET_DELAY) {
      sensorsRelayState = true;
      digitalWrite(PIN_RELAY_SENSORS, HIGH);
      sensorPowerChanged();
      sensorsResetPending = false;
      lastSensorsDetectedTime = now;  // Обновляем время обнаружения после ручного сброса
    }
  }
  
  // Публикация полного состояния MQTT (каждые 30 секунд, только если подключен)
  static unsigned long lastStateMqtt = 0;
  if (mqttSettings.enabled && mqttClient.connected() && 
      (now - lastStateMqtt > (unsigned long)(mqttSettings.stateInterval * 1000) || now < lastStateMqtt)) {
    lastStateMqtt = now;
    publishMqttState();
  }
  
  // Публикация детального JSON для ML (с настраиваемым интервалом)
  static unsigned long lastMLMqtt = 0;
  if (mlSettings.enabled && mqttSettings.enabled && mqttClient.connected()) {
    unsigned long elapsed = (lastMLMqtt == 0) ? 999999 : ((now >= lastMLMqtt) ? (now - lastMLMqtt) : (ULONG_MAX - lastMLMqtt + now));
    if (elapsed >= (unsigned long)(mlSettings.publishInterval * 1000)) {
      lastMLMqtt = now;
      publishMqttML();
    }
  }
  
  phaseDone("mqtt");
  // Обработка результатов сканирования WiFi (асинхронное)
  processWiFiScanResults();
  
  // Обработка команд через Serial (для отладки)
  handleSerialCommands();
  
  // Обработка энкодера
  handleEncoder();
  now = millis(); // Never apply timestamps from before an encoder/MQTT command.
  
  // Проверка и обработка подброса угля
  checkCoalFeeding();
  
  // Управление вентилятором с учетом подброса угля
  if (coalFeedingActive) {
    // Во время подброса угля вентилятор должен быть выключен (закрывает fan cycle)
    if (fanState) {
      setFanDesired(false);
    }
  } else if (systemEnabled && !manualFanControl && !ignitionInProgress && !supplyGuard.fault && !otaSafeMode) {
    // Автоматическое управление вентилятором (не во время розжига — иначе shouldTurnOff гасит FAN сразу)
    static int lastWorkMode = -1;
    if (lastWorkMode != workMode) {
      // Переключение режима - сброс состояний
      comfortState = "WAIT";
      comfortStateStartTime = 0;
      homeTempAtStateStart = 0.0;
      heatingStartTime = 0;
      lastWorkMode = workMode;
    }
    
    if (workMode == 1) {
      // Режим "Комфорт" - управление по температуре в доме
      handleComfortMode(now);
    } else {
      // Режим "Авто" - стандартная логика
      // Включаем вентилятор, если температура подачи ниже (уставка - гистерезис)
      // Выключаем, если температура достигла (уставка + гистерезис)
      if (isSupplyTempValid()) {
      
      // Управление вентилятором
      // Защита от частых переключений
      unsigned long timeSinceLastToggle = (lastFanToggleTime == 0) ? 999999 : 
        ((now >= lastFanToggleTime) ? (now - lastFanToggleTime) : (ULONG_MAX - lastFanToggleTime + now));
      float tempDelta = abs(supplyTemp - lastFanToggleTemp);
      
      // Проверяем условия для включения/выключения с защитой от дребезга
      bool shouldTurnOn = !fanState && 
                          supplyTemp < (autoSettings.setpoint - autoSettings.hysteresis) &&
                          (timeSinceLastToggle >= FAN_TOGGLE_MIN_INTERVAL_MS || lastFanToggleTime == 0) &&
                          (tempDelta >= FAN_TOGGLE_MIN_TEMP_DELTA || lastFanToggleTime == 0);
      
      bool shouldTurnOff = fanState && 
                           supplyTemp >= (autoSettings.setpoint + autoSettings.hysteresis) &&
                           (timeSinceLastToggle >= FAN_TOGGLE_MIN_INTERVAL_MS || lastFanToggleTime == 0) &&
                           (tempDelta >= FAN_TOGGLE_MIN_TEMP_DELTA || lastFanToggleTime == 0);
      
      if (shouldTurnOn && !boilerExtinguished && systemState != "HEATING_TIMEOUT" && systemState != "COAL_BURNED") {
        setFanDesired(true);
        systemState = "HEATING";
        heatingStartTime = now;
        heatProgress.begin(supplyTemp);
        lastFanToggleTime = now;
        lastFanToggleTemp = supplyTemp;
        fanStats.cycleCount++;
        fanStats.dailyCycleCount++;
        saveFanStatsToEEPROM();
      } else if (shouldTurnOff) {
        heatingStartTime = 0;
        setFanDesired(false);
        systemState = "IDLE";
        lastFanToggleTime = now;
        lastFanToggleTemp = supplyTemp;
      }
      
      // 3. Проверка таймаута разогрева — SAFE STOP (FAN OFF + soft stop + coast)
      if (heatingStartTime > 0 && fanState && uint32_t(now - supplyGuard.lastGood) <= SupplyGuard::sampleGapMs) {
        const uint32_t heatNow = millis();
        if (supplyAvailable() && heatProgress.advance(supplyTemp, supplyGuard.lastGood)) {
          heatingStartTime = heatNow ? heatNow : 1;
        }
        unsigned long heatingElapsed = controlElapsed(heatNow, heatingStartTime) / 60000UL;
        if (heatingElapsed >= autoSettings.heatingTimeout) {
          if (supplyTemp < autoSettings.setpoint - 5) {
            systemState = "HEATING_TIMEOUT";
            heatingStartTime = 0;
            setFanDesired(false);
            char details[50];
            snprintf(details, sizeof(details), "T=%.1f set=%.1f t=%dм", supplyTemp, autoSettings.setpoint, autoSettings.heatingTimeout);
            logEvent("HEATING_TIMEOUT", details);
            if (mqttSettings.enabled && mqttClient.connected()) {
              String topic = mqttSettings.prefix + "/event/heating_timeout";
              mqttClient.publish(topic.c_str(), details, false);
            }
            applySystemEnable(false, "heating_timeout");
            KLog.println("[Котел] HEATING_TIMEOUT: вентилятор выключен, soft stop");
          }
        }
      }
      
      // 4. Обнаружение прогорания угля → как погасание (FAN OFF + soft stop)
      static unsigned long lastCoalBurnedCheck = 0;
      if (fanState && isSupplyTempValid() && uint32_t(now - supplyGuard.lastGood) <= SupplyGuard::sampleGapMs && (now - lastCoalBurnedCheck > 60000 || now < lastCoalBurnedCheck)) {
        lastCoalBurnedCheck = now;
        int trend = getTemperatureTrend(&supplyHistory);
        if (trend == -1) {
          if (coalBurnedCheckStart == 0) {
            coalBurnedCheckStart = now;
          }
          unsigned long coalElapsed = (now >= coalBurnedCheckStart) ? (now - coalBurnedCheckStart) : (ULONG_MAX - coalBurnedCheckStart + now);
          if (coalElapsed >= autoSettings.coalMinutes * 60000UL) {
            systemState = "COAL_BURNED";
            boilerExtinguished = true;
            setFanDesired(false);
            char details[50];
            snprintf(details, sizeof(details), "Падение %d мин, T=%.1f", autoSettings.coalMinutes, supplyTemp);
            logEvent("COAL_BURNED", details);
            if (mqttSettings.enabled && mqttClient.connected()) {
              String topic = mqttSettings.prefix + "/event/coal_burned";
              mqttClient.publish(topic.c_str(), details, false);
            }
            applySystemEnable(false, "coal_burned");
            KLog.println("[Котел] COAL_BURNED: вентилятор выключен, soft stop");
          }
        } else {
          coalBurnedCheckStart = 0;
        }
      } else if (!fanState) {
        coalBurnedCheckStart = 0;
      }
      
      // 5. Защита от перегрева
      if (supplyTemp >= autoSettings.overheatTemp) {
        setFanDesired(false);
        if (systemState != "OVERHEAT") {
          char details[40];
          snprintf(details, sizeof(details), "T=%.1f limit=%.1f", supplyTemp, autoSettings.overheatTemp);
          logEvent("OVERHEAT", details);
        }
        systemState = "OVERHEAT";
        KLog.print("[Безопасность] Перегрев! Температура ");
        KLog.print(supplyTemp);
        KLog.print(" >= ");
        KLog.println(autoSettings.overheatTemp);
      } else if (systemState == "OVERHEAT" && supplyTemp < autoSettings.overheatTemp) {
        systemState = "IDLE";
        KLog.println("[Безопасность] Восстановление после перегрева");
      }
      
      // 6. Предупреждение о высокой температуре (maxTemp).
      // Раньше HIGH_TEMP не снимался, пока вентилятор сам не сменит состояние.
      // После остывания ниже порога подача ещё выше точки включения вентилятора,
      // и статус оставался «высокая температура».
      if (supplyTemp >= autoSettings.maxTemp && supplyTemp < autoSettings.overheatTemp) {
        if (systemState != "HEATING_TIMEOUT" && systemState != "COAL_BURNED" && systemState != "OVERHEAT") {
          systemState = "HIGH_TEMP";
        }
      } else if (systemState == "HIGH_TEMP" && supplyTemp < autoSettings.maxTemp) {
        systemState = fanState ? "HEATING" : "IDLE";
        KLog.println("[Котел] Высокая температура снята");
      }
      
      // 7. Проверка погасания котла (только если не в режиме розжига)
      if (!ignitionInProgress && !boilerExtinguished) {
        checkBoilerExtinguished(now);
      }
    }
    }
  }
  
  // Проверка прогресса розжига (для всех режимов)
  if (ignitionInProgress) {
    checkIgnitionProgress(millis());
  }
  
  // Обновление статистики вентилятора
  static unsigned long lastStatsUpdate = 0;
  if (now - lastStatsUpdate > 60000 || now < lastStatsUpdate) {  // Раз в минуту
    lastStatsUpdate = now;
    if (fanState) {
      fanStats.totalWorkTime += 60000;
      fanStats.dailyWorkTime += 60000;
    }
    // Сброс дневной статистики (раз в сутки)
    if (fanStats.lastDayReset == 0 || (now - fanStats.lastDayReset > 86400000UL)) {
      fanStats.dailyWorkTime = 0;
      fanStats.dailyCycleCount = 0;
      fanStats.lastDayReset = now;
      saveFanStatsToEEPROM();
    }
  }
  
  // Автоматическое управление насосом (вкл/выкл + выбег + защита по росту подачи)
  noteLoopStage("pump");
  now = millis();
  updatePumpLogic(now);
  
  // Синхронизация состояния реле с переменными (важно для надежности)
  syncRelays();
  
  // Проверка необходимости перезагрузки (для handleWiFiReset)
  if (pendingRebootTime > 0 && now >= pendingRebootTime) {
    if (isOtaPendingVerify()) {
      otaSerialLine("[OTA] deferred pendingReboot (PENDING_VERIFY)");
      pendingRebootTime = now + 30000UL;  // подождать подтверждение
    } else {
      ESP.restart();
    }
  }
  
  serviceAutoSettingsSave();
  
  // Обновление дисплея (чаще при погасании — для мигания)
  static unsigned long lastDisplayUpdate = 0;
  unsigned long displayInterval = fanState ? 350UL : 1000UL;
  if (now - lastDisplayUpdate > displayInterval || now < lastDisplayUpdate) {
    lastDisplayUpdate = now;
    updateDisplay();
  }
  
  phaseDone("control");
  // Обновление температур с датчиков (каждые 3 секунды для сбора данных за 30 секунд)
  static unsigned long lastTempUpdate = 0;
  if (sensorsRelayState && (requestFreshConversion || tempRequestPending || now - lastTempUpdate >= 3000)) {
    if (!tempRequestPending) lastTempUpdate = now;
    noteLoopStage("temp");
    updateTemperatures();
    serviceSupplyGuard(millis());
  }
  
  // Проверка обнаружения датчиков и автоматический сброс при отсутствии
  checkSensorsDetection();
  
  // Проверка зависания датчиков (0 или 85 градусов) и автоматический сброс питания
  checkSensorsFreeze();
  
  // Вычисление загрузки CPU (обновление раз в секунду)
  // Измеряем время выполнения текущего loop()
  phaseDone("sensors");
  unsigned long loopEndTime = micros();
  unsigned long currentLoopTime;
  
  // Защита от переполнения micros() (происходит каждые ~70 минут)
  if (loopEndTime >= loopStartTime) {
    currentLoopTime = loopEndTime - loopStartTime;
  } else {
    currentLoopTime = (ULONG_MAX - loopStartTime) + loopEndTime + 1UL;
  }
  
  totalLoopTime += currentLoopTime;
  loopCount++;
  unsigned long thisLoopMs = currentLoopTime / 1000UL;
  if (thisLoopMs > maxLoopMs) {
    maxLoopMs = thisLoopMs;
  }
  if (thisLoopMs >= 1500UL) {
    static unsigned long lastSlowLog = 0;
    if (lastSlowLog == 0 || now - lastSlowLog >= 60000UL || now < lastSlowLog) {
      lastSlowLog = now;
      char slow[40];
      snprintf(slow, sizeof(slow), "%lums %s=%lums", thisLoopMs, longest, (unsigned long)longestMs);
      logEvent("LOOP", slow);
    }
  }
  
  // Реальная загрузка: доля времени, проведённого в loop(), от календарного периода
  if (now - lastCpuUpdate >= CPU_UPDATE_INTERVAL || now < lastCpuUpdate) {
    unsigned long elapsedMs = (now >= lastCpuUpdate && lastCpuUpdate > 0)
        ? (now - lastCpuUpdate)
        : CPU_UPDATE_INTERVAL;
    if (elapsedMs < 1) elapsedMs = 1;
    float busyMs = totalLoopTime / 1000.0f;
    cpuLoad = (busyMs / (float)elapsedMs) * 100.0f;
    if (cpuLoad > 100.0f) cpuLoad = 100.0f;
    if (cpuLoad < 0.0f) cpuLoad = 0.0f;
    maxLoopMsPub = maxLoopMs;
    maxLoopMs = 0;
    totalLoopTime = 0;
    loopCount = 0;
    lastCpuUpdate = now;
  }
  
  // Управление встроенным светодиодом в зависимости от статуса WiFi
  static unsigned long lastLedToggle = 0;
  static bool ledState = false;
  bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  
  if (wifiConnected) {
    // WiFi подключен: мигание раз в секунду (500мс вкл, 500мс выкл)
    unsigned long ledInterval = 500;
    if (now - lastLedToggle >= ledInterval || now < lastLedToggle) {
      ledState = !ledState;
      digitalWrite(PIN_LED_BUILTIN, ledState ? HIGH : LOW);
      lastLedToggle = now;
    }
  } else {
    // WiFi не подключен: быстрое мерцание (100мс вкл, 100мс выкл)
    unsigned long ledInterval = 100;
    if (now - lastLedToggle >= ledInterval || now < lastLedToggle) {
      ledState = !ledState;
      digitalWrite(PIN_LED_BUILTIN, ledState ? HIGH : LOW);
      lastLedToggle = now;
    }
  }
  
  // Минимальная задержка для стабильности (уменьшена для лучшей отзывчивости)
  delay(1);
}

