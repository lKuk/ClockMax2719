//-------------------------------------------------------------------
// Умные часы на Arduino / ATmega328P
// Дисплей: 4 матрицы MAX7219, RTC DS1307, датчик SHT21.
// Функции:
//   - часы, дата, день недели, температура и влажность;
//   - один будильник с отложенным повтором;
//   - меню настроек;
//   - быстрый просмотр будильника;
//   - быстрое включение/выключение будильника;
//   - несколько режимов анимации;
//   - калибровка температуры/влажности;
//   - восстановление I2C после ошибок;
//   - пасхалка.
//-------------------------------------------------------------------

#include <Wire.h>
#include <RTClib.h>
#include <avr/wdt.h>
#include <avr/interrupt.h>

// DEBUG false оставляет обычное пользовательское меню.
// DEBUG true открывает дополнительные пункты меню калибровки.
#define DEBUG true

// 4 матрицы
// дисплей 32x8
#define DEVICES 4

// ========= ПИНЫ =========
// Пищалка / пьезоизлучатель.
#define PIN_BUZZER PD6

// Кнопки замыкают вход на GND.
// Поэтому входы работают в режиме INPUT_PULLUP:
#define PIN_UP     PC1
#define PIN_SET    PC0
#define PIN_DOWN   PC2

// MAX7219 подключён программным SPI-подобным интерфейсом.
// Используются прямые операции с PORTD ради скорости и компактности.
#define PIN_CLK    PD2
#define PIN_CS     PD3
#define PIN_DIN    PD4

// ========= КНОПКИ И ВРЕМЕННЫЕ ПОРОГИ =========
const unsigned long REPEAT_DELAY = 200;          // Интервал автоповтора при удержании UP/DOWN в меню.
const unsigned long DEBOUNCE_DELAY = 50;         // Антидребезг: сколько мс состояние должно быть стабильным.
const unsigned long LONG_PRESS_DELAY = 500;      // Пауза перед автоповтором UP/DOWN в меню.
const unsigned long QUICK_LONG_PRESS = 900;      // Долгое нажатие UP/DOWN в основном режиме.
const unsigned long EASTER_HOLD_TIME = 2000;     // Удержание трёх кнопок для ручной пасхалки.
const unsigned long SET_PREV_HOLD_TIME = 900;    // Долгое SET в меню: шаг назад по пунктам.
const unsigned long SET_RESET_HOLD_TIME = 10000; // Очень долгое SET в основном режиме: мягкая перезагрузка.

// ========= ТАЙМЕРЫ =========
const unsigned long SHT_INTERVAL = 2000;         // Опрос SHT21 раз в 2 секунды.
const unsigned long FRAME_INTERVAL = 25;         // Период обновления дисплея, около 40 кадров/с.
const unsigned long EASTER_DURATION = 17000;     // Длительность обычной и часовой пасхалки.
const unsigned long INACTIVITY_TIMEOUT = 120000; // Автовыход из меню через 2 минуты без действий.
const unsigned long ALARM_MAX_DURATION = 600000; // Будильник звонит максимум 10 минут.
const unsigned long QUICK_TOGGLE_DURATION = 2000;// Показ ON/OFF после долгого DOWN.

// ========= SHT21 =========
// Датчик SHT21 работает по I2C.
// Используются команды "no hold master", чтобы не блокировать основной цикл.
const byte SHT21_ADDR = 0x40;
const byte SHT21_CMD_TEMP_NO_HOLD = 0xF3;
const byte SHT21_CMD_HUM_NO_HOLD  = 0xF5;

// Отложить будильник на 5 минут.
const int SNOOZE_MINUTES = 5;

// ========= EEPROM =========
// Старые адреса оставлены совместимыми с исходным скетчем.
// EEPROM обновляется через eeprom_update_byte_custom(), чтобы не делать
// лишних циклов записи, если значение не изменилось.
#define EEPROM_BRIGHTNESS      0
#define EEPROM_SOUND           1
#define EEPROM_YEAR            2
#define EEPROM_ALARM_H         3
#define EEPROM_ALARM_M         4
#define EEPROM_ALARM_EN        5
#define EEPROM_SCROLL_DUR      6

// Новые параметры.
#define EEPROM_ANIM_STYLE      12  // Режим анимации.
#define EEPROM_TEMP_OFFSET     13  // Signed byte через смещение +50.
#define EEPROM_HUM_OFFSET      14  // Signed byte через смещение +50.

// ========= РЕЖИМЫ МЕНЮ =========
// Порядок элементов важен: nextSettingMode() и previousSettingMode()
// переходят по пунктам именно в порядке этого enum.
enum SettingMode : byte {
  SET_NONE = 0,
  SET_HOURS,
  SET_MINUTES,
  SET_YEAR,
  SET_MONTH,
  SET_DAY,
  SET_SOUND,
  SET_BRIGHTNESS,
  SET_SCROLL_DURATION,
  SET_ANIMATION_STYLE,
  SET_ALARM_ENABLE,
  SET_ALARM_HOUR,
  SET_ALARM_MINUTE,
  SET_TEMP_OFFSET,
  SET_HUM_OFFSET
};

// ========= ЭКРАНЫ ОСНОВНОГО РЕЖИМА =========
// Каждый смысловой экран имеет пару состояний:
//   *_IN  — анимация появления;
//   *_OUT — анимация ухода.
// animation_mode() переключает их по кругу.
enum DisplayMode : byte {
  DISP_TIME_IN = 0,
  DISP_TIME_OUT,
  DISP_DATE_IN,
  DISP_DATE_OUT,
  DISP_WEEKDAY_IN,
  DISP_WEEKDAY_OUT,
  DISP_TEMP_IN,
  DISP_TEMP_OUT,
  DISP_HUM_IN,
  DISP_HUM_OUT
};

// ========= СТИЛИ АНИМАЦИИ =========
// Все анимации получают готовый буфер rows[8] шириной 32 пикселя
// и маскируют/сдвигают его разными способами.
enum AnimationStyle : byte {
  ANIM_SLIDE = 0,     // Классический горизонтальный сдвиг.
  ANIM_VERTICAL = 1,  // Появление/исчезновение строками сверху вниз.
  ANIM_DIAGONAL = 2,  // Диагональное проявление.
  ANIM_CURTAIN = 3,   // Шторка из центра.
  ANIM_WIPE = 4,      // Заполнение слева направо.
  ANIM_CHECKER = 5,   // Шахматное проявление.
  ANIM_WAVE = 6,      // Волна по строкам.
  ANIM_BLINDS = 7,    // Вертикальные жалюзи.
  ANIM_RADAR = 8,     // Радарный луч из центра.
  ANIM_SPARKLE = 9    // Искры / пиксельное проявление.
};

// ========= СОСТОЯНИЯ ДАТЧИКА =========
// Опрос SHT21 разделён на несколько шагов, чтобы не задерживать loop().
enum SHTState : byte {
  SHT_IDLE = 0,
  SHT_WAIT_TEMP,
  SHT_WAIT_HUM
};

// ========= СТРУКТУРА КНОПКИ =========
// Здесь хранится всё состояние одной физической кнопки:
// сырое чтение, стабильное состояние, события нажатия/отпускания,
// время удержания и флаг обработки долгого нажатия.
struct ButtonState {
  byte bit;                       // Бит в PINC, к которому подключена кнопка.
  bool stablePressed;             // Стабильное состояние после антидребезга.
  bool lastRawPressed;            // Последнее сырое состояние.
  bool pressEvent;                // true ровно один цикл loop() при нажатии.
  bool releaseEvent;              // true ровно один цикл loop() при отпускании.
  unsigned long lastRawChange;    // Когда сырое состояние изменилось.
  unsigned long pressedSince;     // С какого времени кнопка стабильно нажата.
  unsigned long lastRepeat;       // Время последнего автоповтора.
  bool longHandled;               // Долгое нажатие уже обработано.
};

// ========= ВРЕМЯ =========
// Год хранится как 0..99 относительно 2000 года,
// чтобы экономить память и EEPROM.
int hours = 0;
int minutes = 0;
int seconds = 0;
int day = 1;
int month = 1;
int year = 26;
int weekDay = 1;   // 1 - понедельник, 7 - воскресенье.

// ========= БУДИЛЬНИК =========
int alarmHour = 0;
int alarmMinute = 0;
bool alarmEnabled = false;
bool alarmTriggered = false;

unsigned long alarmStartTime = 0;
unsigned long alarmSoundTimer = 0;
unsigned long lastAlarmBrightnessToggle = 0;
bool alarmBrightnessHigh = false;
int originalBrightness = 0;

// Защита от повторного срабатывания будильника в тот же день.
// Без этого будильник мог бы запускаться заново при совпадении часа/минуты.
int lastAlarmDay = -1;
int lastAlarmMonth = -1;
int lastAlarmYear = -1;

// Snooze / отложенный будильник.
bool snoozeActive = false;
int snoozeHour = 0;
int snoozeMinute = 0;

// ========= НАСТРОЙКИ =========
int brightness = 0;          // Яркость MAX7219: 0..7.
int scrollDuration = 5;      // Длительность удержания/прокрутки: 0..9.
bool soundEnabled = true;    // Пользовательское включение/выключение звука.
byte animationStyle = ANIM_SLIDE;

// Калибровка датчика из меню.
// Значения ограничены диапазоном -9..+9.
int humOffset = 0;           // Поправка влажности, %.
int tempOffsetC = -2;        // Поправка температуры, градусы C.

// ========= ДАТЧИК =========
float val_h = 0.0;
float val_t = 0.0;
bool sensorOk = false;
byte sensorFailCount = 0;
byte rtcFailCount = 0;
unsigned long lastSensorReadTime = 0;
SHTState shtState = SHT_IDLE;
unsigned long shtRequestTime = 0;
float shtTempBuffer = 0.0;

// ========= ДИСПЛЕЙ =========
byte colonMask = 0;          // 0 или 3; используется для мигания двоеточия.
byte displayMode = DISP_TIME_IN;
int scrollOffset = 0;        // Общая фаза текущей анимации.
bool holdScroll = false;     // Пауза автоматической смены экранов.

// ========= РЕЖИМ НАСТРОЕК =========
SettingMode settingMode = SET_NONE;
bool timeChanged = false;    // true, если пользователь менял часы/дату.

// ========= ТАЙМЕРЫ =========
int lastMinuteValue = -1;    // Для обнаружения смены минуты.
unsigned long lastSecondTime = 0;
unsigned long lastColonBlink = 0;
unsigned long lastActivityTime = 0;
unsigned long lastFrameTime = 0;

// ========= ЗВУКОВЫЕ СИГНАЛЫ =========
// управляет коротким двойным сигналом часа.
byte beepStage = 0;
unsigned long beepTimer = 0;

// ========= БЫСТРЫЕ ЭКРАНЫ И ПАСХАЛКА =========
bool quickAlarmViewActive = false;
unsigned long quickAlarmViewStart = 0;

bool quickToggleViewActive = false;
unsigned long quickToggleViewStart = 0;

bool easterActive = false;
unsigned long easterStart = 0;

// ========= RTC =========
RTC_DS1307 rtc;
bool rtcPresent = false;
bool setLongPressHandled = false;

// ========= КНОПКИ =========
ButtonState btnSet  = {PIN_SET,  false, false, false, false, 0, 0, 0, false};
ButtonState btnUp   = {PIN_UP,   false, false, false, false, 0, 0, 0, false};
ButtonState btnDown = {PIN_DOWN, false, false, false, false, 0, 0, 0, false};

// ========= ТАБЛИЦЫ СИМВОЛОВ =========
// Каждый символ — 8 байт, по одному байту на строку.
// Старший бит байта соответствует левому пикселю символа.
const byte digits[10][8] = {
  {0x3C,0x66,0x66,0x66,0x66,0x66,0x66,0x3C},
  {0x18,0x38,0x18,0x18,0x18,0x18,0x18,0x3C},
  {0x3C,0x66,0x06,0x0C,0x18,0x30,0x60,0x7E},
  {0x3C,0x66,0x06,0x1C,0x06,0x06,0x66,0x3C},
  {0x0C,0x18,0x30,0x60,0x6C,0x7E,0x0C,0x0C},
  {0x7E,0x60,0x60,0x7C,0x06,0x06,0x66,0x3C},
  {0x3C,0x66,0x60,0x7C,0x66,0x66,0x66,0x3C},
  {0x7E,0x66,0x06,0x0C,0x18,0x18,0x18,0x18},
  {0x3C,0x66,0x66,0x3C,0x66,0x66,0x66,0x3C},
  {0x3C,0x66,0x66,0x66,0x3E,0x06,0x66,0x3C}
};

const byte spaceSymbol[8]       = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
const byte degreeSymbol[8]      = {0x70,0xD8,0xD8,0x70,0x00,0x00,0x00,0x00};
const byte percentSymbol[8]     = {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00};
const byte humiditySymbol[8]    = {0x00,0x00,0x60,0x60,0x7C,0x66,0x66,0x66};
const byte temperatureSymbol[8] = {0x00,0x00,0x30,0x30,0x7C,0x30,0x34,0x18};
const byte errorSymbol[8]       = {0x7E,0x60,0x60,0x7C,0x60,0x60,0x60,0x7E};
const byte minusSymbol[8]       = {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00};
const byte plusSymbol[8]        = {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00};

// Пасхалка: глаза смотрят прямо, вправо и влево.
const byte eyeMain[4][8] = {
  {0x03, 0x06, 0x0c, 0x0c, 0x0c, 0x0c, 0x1c, 0x07},
  {0xf0, 0x18, 0x0c, 0xcc, 0xcc, 0xcc, 0x0d, 0xfb},
  {0x0f, 0x18, 0x30, 0x33, 0x33, 0x33, 0xb0, 0xdf},
  {0xc0, 0x60, 0x30, 0x30, 0x30, 0x30, 0x38, 0xe0}
};
const byte eyeRight[4][8] = {
  {0x01, 0x03, 0x06, 0x06, 0x06, 0x06, 0x0e, 0x03},
  {0xf8, 0x0c, 0x06, 0x36, 0x36, 0x26, 0x06, 0xfd},
  {0x7, 0xc, 0x18, 0x18, 0x18, 0x18, 0xd8, 0xef},
  {0xe0, 0x30, 0x18, 0xd8, 0xd8, 0x98, 0x18, 0xf0}
};
const byte eyeLeft[4][8] = {
  {0x07, 0x0c, 0x18, 0x1b, 0x1b, 0x19, 0x18, 0x0f},
  {0xe0, 0x30, 0x18, 0x18, 0x18, 0x18, 0x1b, 0xf7},
  {0x1f, 0x30, 0x60, 0x6c, 0x6c, 0x64, 0x60, 0xbf},
  {0x80, 0xc0, 0x60, 0x60, 0x60, 0x60, 0x70, 0xc0}
};

// Пасхалка: левый глаз прищуривается и подмигивает.
const byte eyeBending1[4][8] = {
  {0x3, 0x6, 0xc, 0xc, 0xc, 0xc, 0x1c, 0x7},
  {0xf0, 0x18, 0xc, 0xcc, 0xcc, 0xcc, 0xd, 0xfb},
  {0x0, 0x0, 0xf, 0x18, 0x33, 0x33, 0xb0, 0xdf},
  {0x0, 0x0, 0xc0, 0x60, 0x30, 0x30, 0x30, 0xe0}
};
const byte eyeBending2[4][8] = {
  {0x0, 0x3, 0x6, 0xc, 0xc, 0xc, 0x1c, 0x7},
  {0x0, 0xf0, 0x18, 0xcc, 0xcc, 0xcc, 0xd, 0xfb},
  {0x0, 0x0, 0x0, 0xf, 0x18, 0x30, 0x80, 0xc0},
  {0x0, 0x0, 0x0, 0xc0, 0x60, 0x30, 0x0, 0x0}
};

// Пасхалка: В солнечных очках.
const byte eyeGlasses[4][8] = {
  {0x3f, 0x3f, 0x15, 0xa, 0x5, 0x3, 0x0, 0x0},
  {0xff, 0xfe, 0xfc, 0xf8, 0x70, 0xe0, 0x1, 0x3},
  {0xff, 0x7f, 0x2b, 0x15, 0xa, 0x7, 0x80, 0xc0},
  {0xfc, 0xfc, 0xf8, 0xf0, 0xe0, 0xc0, 0x0, 0x0}
};

// Пасхалка: Глаза закрываются и показывается мордочка
const byte eyeMuzzle[4][8] = {
  {0x3, 0x6, 0xc, 0xc, 0xc, 0x7, 0x0, 0x0},
  {0xf0, 0x18, 0xcc, 0xcc, 0xd, 0xfb, 0x0, 0xf},
  {0xf, 0x18, 0x33, 0x33, 0xb0, 0xdf, 0x0, 0xf0},
  {0xc0, 0x60, 0x30, 0x30, 0x30, 0xe0, 0x0, 0x0}
};
const byte eyeSmile[4][8] = {
  {0x3, 0x6, 0xc, 0x0, 0x0, 0x0, 0x0, 0x0},
  {0xf0, 0x18, 0xc, 0x1, 0x3, 0x0, 0x18, 0xf},
  {0xf, 0x18, 0x30, 0x80, 0xc0, 0x0, 0x18, 0xf0},
  {0xc0, 0x60, 0x30, 0x0, 0x0, 0x0, 0x0, 0x0}

};

// Иконки 
// Нарисованы как три 8x8 символа и четвёртая позиция под значение.
const byte iconAlarm[3][8] = {
  {0x7E,0x60,0x60,0x7C,0x66,0x66,0x66,0x7C},
  {0x00,0x00,0x91,0x92,0x92,0x72,0x12,0x67},
  {0x00,0x00,0x80,0x40,0x40,0x40,0x40,0xE0}
};

const byte iconSound[3][8] = {
  {0x3C,0x66,0x06,0x1C,0x06,0x06,0x66,0x3C},
  {0x00,0x00,0xC4,0xA4,0xE4,0x93,0x90,0xE3},
  {0x00,0x00,0xA4,0xA8,0xB0,0xA8,0xA4,0x24}
};

const byte iconSpeed[3][8] = {
  {0x78,0xCC,0xC1,0xC1,0xC1,0xC1,0xCD,0x79},
  {0x00,0x00,0x26,0x49,0x89,0x49,0x29,0x26},
  {0x00,0x00,0x70,0x48,0x48,0x70,0x40,0x40}
};

const byte iconAnim[3][8] = {
  {0x30, 0x48, 0xCD, 0xCD, 0xCD, 0xFD, 0xCD, 0xCD},
  {0x00, 0x00, 0x29, 0x29, 0x29, 0xEB, 0x2D, 0x29},
  {0x00, 0x00, 0x44, 0x6C, 0x54, 0x44, 0x44, 0x44}
};

const byte iconClock[2][8] = {
  {0x07,0x08,0x11,0x11,0x11,0x10,0x08,0x07},
  {0xE0,0x10,0x08,0x08,0xE8,0x08,0x10,0xE0}
};

const byte iconBright[3][8] = {
  {0x3E,0x66,0x66,0x3E,0x1E,0x36,0x66,0x66},
  {0x00,0x00,0xE4,0x95,0x96,0xE5,0x84,0x84},
  {0x00,0x00,0x80,0x00,0x00,0x00,0x80,0x80}
};

// Буквы дней недели: П, Н, В, Т, С, Р, Ч, Б.
// Из них собираются сокращения: ПН, ВТ, СР, ЧТ, ПТ, СБ, ВС.
const byte weekSym[8][8] = {
  {0xFE,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6},
  {0xC6,0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6},
  {0xFC,0xC6,0xC6,0xFC,0xC6,0xC6,0xC6,0xFC},
  {0xFF,0x18,0x18,0x18,0x18,0x18,0x18,0x18},
  {0x7C,0xC6,0xC0,0xC0,0xC0,0xC0,0xC6,0x7C},
  {0xFC,0xC6,0xC6,0xC6,0xFC,0xC0,0xC0,0xC0},
  {0xC6,0xC6,0xC6,0xC6,0xFE,0x06,0x06,0x06},
  {0xFE,0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xFC}
};

// ========= SETUP =========
void setup() {
  // Watchdog защищает от зависаний.
  // Если loop() не будет сбрасывать сторожевой таймер чаще 2 секунд,
  // микроконтроллер автоматически перезагрузится.
  wdt_enable(WDTO_2S);

  // Настройка портов:
  //   пищалка и линии MAX7219 — выходы;
  //   кнопки — входы с подтяжкой.
  DDRD |= (1 << PIN_BUZZER);
  DDRD |= (1 << PIN_DIN) | (1 << PIN_CS) | (1 << PIN_CLK);

  // Кнопки явно переводим во входы и включаем внутреннюю подтяжку к VCC.
  DDRC &= ~((1 << PIN_SET) | (1 << PIN_UP) | (1 << PIN_DOWN));
  PORTC |= (1 << PIN_SET) | (1 << PIN_UP) | (1 << PIN_DOWN);

  // Запуск I2C.
  Wire.begin();

#if defined(WIRE_HAS_TIMEOUT)
  // Таймаут защищает от вечного зависания Wire, если ведомое устройство
  // удерживает шину или пропало во время обмена.
  Wire.setWireTimeout(3000, true);
#endif

  initRTC();
  loadSettings();
  initMAX7219();

  // Инициализация программных таймеров текущим millis().
  unsigned long now = millis();
  lastSecondTime = now;
  lastColonBlink = now;
  lastActivityTime = now;
  lastFrameTime = now;
  lastSensorReadTime = now - SHT_INTERVAL; // Первый опрос датчика сразу после старта.
  lastMinuteValue = minutes;
}

// ========= LOOP =========
void loop() {
  unsigned long now = millis();

  // Сброс watchdog должен выполняться регулярно.
  wdt_reset();

  // Все подсистемы работают неблокирующе.
  // Это позволяет одновременно обрабатывать кнопки, дисплей, I2C, будильник и звук.
  updateTime(now);
  processSHT21Async(now);
  processHourSignal(now);
  processBeep(now);
  processAlarm(now);
  processColonBlink(now);
  handleButtons(now);
  updateDisplay(now);
}

// ========= ИНИЦИАЛИЗАЦИЯ RTC И НАСТРОЕК =========
void initRTC() {
  if (rtc.begin()) {
    rtcPresent = true;

    // Если RTC остановлен, ставим время компиляции скетча.
    if (!rtc.isrunning()) {
      rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    }

    DateTime now = rtc.now();
    hours = now.hour();
    minutes = now.minute();
    seconds = now.second();
    day = now.day();
    month = now.month();
    year = now.year() - 2000;
  } else {
    rtcPresent = false;

    // Если RTC нет, хотя бы восстановим год из EEPROM,
    // чтобы дата программного хода начиналась более разумно.
    byte y = eeprom_read_byte_custom(EEPROM_YEAR);
    if (y <= 99) year = y;
  }
}

void loadSettings() {
  // Каждый параметр читается из EEPROM и проверяется на допустимый диапазон.
  // Если значение повреждено или EEPROM пустой, записывается безопасное значение.

  byte br = eeprom_read_byte_custom(EEPROM_BRIGHTNESS);
  brightness = br <= 7 ? br : 0;
  if (br > 7) eeprom_update_byte_custom(EEPROM_BRIGHTNESS, brightness);

  byte se = eeprom_read_byte_custom(EEPROM_SOUND);
  soundEnabled = se <= 1 ? se : true;
  if (se > 1) eeprom_update_byte_custom(EEPROM_SOUND, soundEnabled);

  byte sd = eeprom_read_byte_custom(EEPROM_SCROLL_DUR);
  scrollDuration = sd <= 9 ? sd : 5;
  if (sd > 9) eeprom_update_byte_custom(EEPROM_SCROLL_DUR, scrollDuration);

  byte st = eeprom_read_byte_custom(EEPROM_ANIM_STYLE);
  animationStyle = st <= 9 ? st : ANIM_SLIDE;
  if (st > 9) eeprom_update_byte_custom(EEPROM_ANIM_STYLE, animationStyle);

  byte ah = eeprom_read_byte_custom(EEPROM_ALARM_H);
  alarmHour = ah <= 23 ? ah : 0;
  if (ah > 23) eeprom_update_byte_custom(EEPROM_ALARM_H, alarmHour);

  byte am = eeprom_read_byte_custom(EEPROM_ALARM_M);
  alarmMinute = am <= 59 ? am : 0;
  if (am > 59) eeprom_update_byte_custom(EEPROM_ALARM_M, alarmMinute);

  byte ae = eeprom_read_byte_custom(EEPROM_ALARM_EN);
  alarmEnabled = ae <= 1 ? ae : false;
  if (ae > 1) eeprom_update_byte_custom(EEPROM_ALARM_EN, alarmEnabled);

  tempOffsetC = readSignedSetting(EEPROM_TEMP_OFFSET, -2, -9, 9);
  humOffset = readSignedSetting(EEPROM_HUM_OFFSET, 0, -9, 9);
}

void initMAX7219() {
  // Последовательность настройки MAX7219:
  // 0x0F — display test,
  // 0x0C — shutdown,
  // 0x0A — intensity,
  // 0x09 — decode mode,
  // 0x0B — scan limit.
  max7219_writeAll(0x0F, 0x00);
  max7219_writeAll(0x0C, 0x01);
  max7219_writeAll(0x0A, brightness);
  max7219_writeAll(0x09, 0x00);
  max7219_writeAll(0x0B, 0x07);
  clearDisplay();
}

// ========= ВРЕМЯ =========
bool isTimeSettingMode(SettingMode mode) {
  // Эта функция нужна, чтобы не перетирать ручной ввод временем из RTC,
  // пока пользователь настраивает часы, дату или год.
  return mode >= SET_HOURS && mode <= SET_DAY;
}

void updateTime(unsigned long now) {
  // while вместо if позволяет корректно догнать время,
  // если loop() на короткое время был занят.
  while (now - lastSecondTime >= 1000) {
    lastSecondTime += 1000;

    bool editingTime = isTimeSettingMode(settingMode) || timeChanged;

    if (rtcPresent && !editingTime) {
      DateTime rtcNow = rtc.now();

      // Простая проверка валидности ответа RTC.
      // Если DS1307 вернул мусор, пробуем восстановить I2C после нескольких ошибок.
      if (rtcNow.month() >= 1 && rtcNow.month() <= 12 && rtcNow.day() >= 1 && rtcNow.day() <= 31) {
        hours = rtcNow.hour();
        minutes = rtcNow.minute();
        seconds = rtcNow.second();
        day = rtcNow.day();
        month = rtcNow.month();
        year = rtcNow.year() - 2000;
        rtcFailCount = 0;
      } else {
        rtcFailCount++;
        if (rtcFailCount >= 3) {
          recoverI2C();
          rtcFailCount = 0;
        }
      }
    } else if (!rtcPresent) {
      // Резервный программный ход, если RTC не найден.
      // Точность зависит от кварца/частоты микроконтроллера.
      tickOneSecond();
    }
  }
}

void tickOneSecond() {
  seconds++;

  if (seconds >= 60) {
    seconds = 0;
    minutes++;

    if (minutes >= 60) {
      minutes = 0;
      hours++;

      if (hours >= 24) {
        hours = 0;
        day++;

        int dim = daysInMonth(month, year);
        if (day > dim) {
          day = 1;
          month++;

          if (month > 12) {
            month = 1;
            year++;
            if (year > 99) year = 0;
            eeprom_update_byte_custom(EEPROM_YEAR, year);
          }
        }
      }
    }
  }
}

void saveTimeIfChanged() {
  if (!timeChanged) return;

  // Защита от некорректной даты перед записью в RTC.
  if (month < 1) month = 1;
  if (month > 12) month = 12;

  int dim = daysInMonth(month, year);
  if (day < 1) day = 1;
  if (day > dim) day = dim;

  if (hours < 0) hours = 0;
  if (hours > 23) hours = 23;
  if (minutes < 0) minutes = 0;
  if (minutes > 59) minutes = 59;
  if (seconds < 0) seconds = 0;
  if (seconds > 59) seconds = 0;

  if (rtcPresent) {
    rtc.adjust(DateTime(year + 2000, month, day, hours, minutes, seconds));
  }

  eeprom_update_byte_custom(EEPROM_YEAR, year);

  // После ручной установки не даём updateTime() сразу сделать лишний шаг.
  lastSecondTime = millis();
  lastMinuteValue = minutes;
  timeChanged = false;
}

// ========= SHT21 И ВОССТАНОВЛЕНИЕ I2C =========
void processSHT21Async(unsigned long now) {
  // Состояние 1: датчик свободен, пора начинать измерение температуры.
  if (shtState == SHT_IDLE) {
    if (now - lastSensorReadTime >= SHT_INTERVAL) {
      lastSensorReadTime = now;

      Wire.beginTransmission(SHT21_ADDR);
      Wire.write(SHT21_CMD_TEMP_NO_HOLD);

      if (Wire.endTransmission() == 0) {
        shtRequestTime = now;
        shtState = SHT_WAIT_TEMP;
      } else {
        markSensorFail();
      }
    }
  }

  // Состояние 2: ждём готовность температуры.
  // Для SHT21 температура без hold обычно готова примерно за 85 мс.
  else if (shtState == SHT_WAIT_TEMP) {
    if (now - shtRequestTime >= 90) {
      Wire.requestFrom((uint8_t)SHT21_ADDR, (uint8_t)2);

      if (Wire.available() == 2) {
        uint16_t raw = ((uint16_t)Wire.read() << 8) | Wire.read();
        raw &= 0xFFFC; // Два младших бита — статус, их нужно отбросить.
        shtTempBuffer = -46.85 + 175.72 * (raw / 65536.0);

        // Сразу запускаем измерение влажности.
        Wire.beginTransmission(SHT21_ADDR);
        Wire.write(SHT21_CMD_HUM_NO_HOLD);

        if (Wire.endTransmission() == 0) {
          shtRequestTime = now;
          shtState = SHT_WAIT_HUM;
        } else {
          markSensorFail();
          shtState = SHT_IDLE;
        }
      } else {
        markSensorFail();
        shtState = SHT_IDLE;
      }
    }
  }

  // Состояние 3: ждём готовность влажности.
  else if (shtState == SHT_WAIT_HUM) {
    if (now - shtRequestTime >= 50) {
      Wire.requestFrom((uint8_t)SHT21_ADDR, (uint8_t)2);

      if (Wire.available() == 2) {
        uint16_t raw = ((uint16_t)Wire.read() << 8) | Wire.read();
        raw &= 0xFFFC;
        float h = -6.0 + 125.0 * (raw / 65536.0);

        // Применяем пользовательскую калибровку влажности.
        h += humOffset;
        if (h < 0.0) h = 0.0;
        if (h > 100.0) h = 100.0;

        // Температуру корректируем после полного успешного цикла измерения.
        val_t = shtTempBuffer + tempOffsetC;
        val_h = h;
        sensorOk = true;
        sensorFailCount = 0;
      } else {
        markSensorFail();
      }

      shtState = SHT_IDLE;
    }
  }
}

void markSensorFail() {
  sensorFailCount++;

  // Один случайный сбой I2C больше не гасит показания сразу.
  // Ошибку на экране показываем только после нескольких подряд неудачных чтений.
  if (sensorFailCount >= 3) {
    sensorOk = false;
  }

  // Если I2C несколько раз подряд дал ошибку, перезапускаем шину.
  if (sensorFailCount >= 10) {
    recoverI2C();
    sensorFailCount = 0;
  }
}

void recoverI2C() {
  // Полная переинициализация Wire помогает после зависаний I2C.
  Wire.end();
  Wire.begin();

#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(3000, true);
#endif

  shtState = SHT_IDLE;
  rtcPresent = rtc.begin();
}

// ========= ЗВУК =========
void startHourBeep() {
  // Звуковой часовой сигнал зависит от настройки
  if (!soundEnabled) 
    return;

  beepStage = 1;
  beepTimer = millis();
  tone(PIN_BUZZER, 1000, 150);
}

void processBeep(unsigned long now) {
  // Двойной короткий сигнал реализован как простая машина состояний:
  // первый тон запускается в startHourBeep(), второй — через 250 мс.
  if (beepStage == 1 && now - beepTimer >= 250) {
    beepStage = 2;
    beepTimer = now;
    tone(PIN_BUZZER, 1000, 150);
  } else if (beepStage == 2 && now - beepTimer >= 250) {
    beepStage = 0;
  }
}

void processHourSignal(unsigned long now) {
  // Событие "сменилась минута" используется для:
  //   - запуска часового звука;
  //   - запуска пасхалки при каждой xx:00.
  if (minutes != lastMinuteValue && settingMode == SET_NONE) {
    lastMinuteValue = minutes;

    // Пасхалка
    if (minutes == 0 || minutes == 30) 
      activateEaster(now);

    // Звуковой сигнал 
    if (minutes == 0) // if (hours >= 8 && hours < 22)
      startHourBeep();
  }
}

// ========= БУДИЛЬНИК =========
void processAlarm(unsigned long now) {
  bool alreadyRangToday =
    lastAlarmDay == day &&
    lastAlarmMonth == month &&
    lastAlarmYear == year;

  bool regularAlarmTime =
    alarmEnabled &&
    !alarmTriggered &&
    !alreadyRangToday &&
    hours == alarmHour &&
    minutes == alarmMinute &&
    seconds == 0;

  bool snoozeAlarmTime =
    snoozeActive &&
    !alarmTriggered &&
    hours == snoozeHour &&
    minutes == snoozeMinute &&
    seconds == 0;

  if (regularAlarmTime || snoozeAlarmTime) {
    startAlarm(now);

    if (regularAlarmTime) {
      lastAlarmDay = day;
      lastAlarmMonth = month;
      lastAlarmYear = year;
    }

    snoozeActive = false;
  }

  if (alarmTriggered) {
    // Прерывистый звук будильника.
    if (now - alarmSoundTimer >= 500) {
      alarmSoundTimer = now;
      tone(PIN_BUZZER, 2000, 300);
    }

    // Мигание яркости дисплея во время будильника.
    if (now - lastAlarmBrightnessToggle >= 500) {
      lastAlarmBrightnessToggle = now;
      alarmBrightnessHigh = !alarmBrightnessHigh;
      max7219_writeAll(0x0A, alarmBrightnessHigh ? 7 : 0);
    }

    // Автоотключение будильника.
    if (now - alarmStartTime >= ALARM_MAX_DURATION) {
      stopAlarm(false);
    }
  }
}

void startAlarm(unsigned long now) {
  alarmTriggered = true;
  alarmSoundTimer = now;
  alarmStartTime = now;

  originalBrightness = brightness;
  alarmBrightnessHigh = false;
  lastAlarmBrightnessToggle = now;
  max7219_writeAll(0x0A, 0);
}

void stopAlarm(bool restoreActivityTime) {
  alarmTriggered = false;
  noTone(PIN_BUZZER);
  max7219_writeAll(0x0A, brightness);

  if (restoreActivityTime) {
    lastActivityTime = millis();
  }
}

void snoozeAlarm() {
  int total = hours * 60 + minutes + SNOOZE_MINUTES;
  total %= 24 * 60;

  snoozeHour = total / 60;
  snoozeMinute = total % 60;
  snoozeActive = true;
  stopAlarm(true);
}

void toggleAlarmQuick(unsigned long now) {
  alarmEnabled = !alarmEnabled;
  eeprom_update_byte_custom(EEPROM_ALARM_EN, alarmEnabled ? 1 : 0);

  quickToggleViewActive = true;
  quickToggleViewStart = now;
  quickAlarmViewActive = false;

  if (soundEnabled)
    tone(PIN_BUZZER, alarmEnabled ? 1200 : 400, 120);
}

// ========= ОБРАБОТКА КНОПОК =========
void updateButton(ButtonState &button, unsigned long now) {
  button.pressEvent = false;
  button.releaseEvent = false;

  // Из-за INPUT_PULLUP нажатая кнопка читается как 0.
  bool rawPressed = ((PINC >> button.bit) & 1) == 0;

  if (rawPressed != button.lastRawPressed) {
    button.lastRawPressed = rawPressed;
    button.lastRawChange = now;
  }

  // Состояние считается реальным только после DEBOUNCE_DELAY стабильности.
  if (now - button.lastRawChange >= DEBOUNCE_DELAY) {
    if (rawPressed != button.stablePressed) {
      button.stablePressed = rawPressed;

      if (button.stablePressed) {
        button.pressEvent = true;
        button.pressedSince = now;
        button.lastRepeat = now;
        button.longHandled = false;
      } else {
        button.releaseEvent = true;
      }
    }
  }
}

bool repeatDue(ButtonState &button, unsigned long now) {
  // Автоповтор используется только при удержании UP/DOWN в меню.
  if (!button.stablePressed) return false;
  if (now - button.pressedSince < LONG_PRESS_DELAY) return false;
  if (now - button.lastRepeat < REPEAT_DELAY) return false;

  button.lastRepeat = now;
  return true;
}

void handleButtons(unsigned long now) {
  updateButton(btnSet, now);
  updateButton(btnUp, now);
  updateButton(btnDown, now);

  // Пока активна пасхалка, обычные действия кнопок игнорируются,
  // чтобы случайные нажатия не сбивали анимацию.
  if (easterActive) return;

  // Во время будильника:
  //   UP       — отложить на SNOOZE_MINUTES;
  //   DOWN/SET — выключить.
  if (alarmTriggered) {
    if (btnUp.pressEvent) {
      snoozeAlarm();
      return;
    }

    if (btnDown.pressEvent || btnSet.pressEvent) {
      stopAlarm(true);
      return;
    }
  }

  // Долгое удержание SET имеет два разных действия:
  // 1) в меню — вернуться на предыдущий пункт;
  // 2) в основном режиме — мягкая перезагрузка после очень долгого удержания.
  // setLongPressHandled нужен, чтобы отпускание SET после долгого удержания
  // не сработало как обычное короткое нажатие.
  if (btnSet.stablePressed) {
    if (settingMode != SET_NONE && !setLongPressHandled && now - btnSet.pressedSince >= SET_PREV_HOLD_TIME) {
      setLongPressHandled = true;
      previousSettingMode(now);
      return;
    }

    if (settingMode == SET_NONE && !setLongPressHandled && now - btnSet.pressedSince >= SET_RESET_HOLD_TIME) {
      setLongPressHandled = true;
      softReset();
    }
  }

  if (settingMode == SET_NONE) {
    handleMainModeButtons(now);
  } else {
    handleSettingModeButtons(now);
  }

  // Автовыход из меню при бездействии.
  if (settingMode != SET_NONE && now - lastActivityTime >= INACTIVITY_TIMEOUT) {
    saveTimeIfChanged();
    settingMode = SET_NONE;
    displayMode = DISP_TIME_IN;
    scrollOffset = 0;
    holdScroll = false;
    lastActivityTime = now;
  }
}

void handleMainModeButtons(unsigned long now) {
  // SET отпущена — вход в меню.
  if (btnSet.releaseEvent) {
    if (!setLongPressHandled) {
      nextSettingMode(now);
    }
    setLongPressHandled = false;
    return;
  }

  // Долгий UP — быстрый просмотр будильника только пока кнопка удерживается.
  // Если будильник включен — показываем его время.
  // Если выключен — показываем пасхалку без запуска общего easterActive-режима.
  if (btnUp.stablePressed && !btnUp.longHandled && now - btnUp.pressedSince >= QUICK_LONG_PRESS) {
    btnUp.longHandled = true;
    quickAlarmViewActive = true;
    quickAlarmViewStart = now;
    quickToggleViewActive = false;

    if (soundEnabled) 
      tone(PIN_BUZZER, alarmEnabled ? 900 : 1500, 80);
  }

  // Долгий DOWN — быстро включить/выключить будильник.
  if (btnDown.stablePressed && !btnDown.longHandled && now - btnDown.pressedSince >= QUICK_LONG_PRESS) {
    btnDown.longHandled = true;
    toggleAlarmQuick(now);
  }

  // Короткий UP — пауза/продолжение прокрутки.
  if (btnUp.releaseEvent) {
    if (!btnUp.longHandled) {
      holdScroll = !holdScroll;
      quickAlarmViewActive = false;
      quickToggleViewActive = false;
      if (soundEnabled) 
        tone(PIN_BUZZER, 500, 80);
    }

    btnUp.longHandled = false;
    lastActivityTime = now;
  }

  // Короткий DOWN — следующий смысловой экран.
  if (btnDown.releaseEvent) {
    if (!btnDown.longHandled) {
      displayMode = ((displayMode / 2) * 2 + 2) % 10;
      scrollOffset = 0;
      holdScroll = false;
      quickAlarmViewActive = false;
      quickToggleViewActive = false;
      if (soundEnabled) 
        tone(PIN_BUZZER, 500, 80);
    }

    btnDown.longHandled = false;
    lastActivityTime = now;
  }
}

void handleSettingModeButtons(unsigned long now) {
  // SET отпущена — следующий пункт меню.
  if (btnSet.releaseEvent) {
    if (!setLongPressHandled) {
      nextSettingMode(now);
    }
    setLongPressHandled = false;
    return;
  }

  bool upAction = btnUp.pressEvent || repeatDue(btnUp, now);
  bool downAction = btnDown.pressEvent || repeatDue(btnDown, now);

  if (upAction) {
    processUpDown(true, btnUp.pressEvent);
    lastActivityTime = now;
    if (soundEnabled) 
      tone(PIN_BUZZER, 500, 80);
  }

  if (downAction) {
    processUpDown(false, btnDown.pressEvent);
    lastActivityTime = now;
    if (soundEnabled)
      tone(PIN_BUZZER, 500, 80);
  }
}

void nextSettingMode(unsigned long now) {
  SettingMode oldMode = settingMode;
  byte next = (byte)settingMode + 1;

  // В обычном режиме меню заканчивается на настройке минут будильника.
  // При DEBUG=true доступны ещё пункты калибровки датчика.
  if (DEBUG == true && next > SET_HUM_OFFSET) 
    next = SET_NONE;
  if (DEBUG == false && next > SET_ALARM_MINUTE) 
    next = SET_NONE;

  settingMode = (SettingMode)next;

  // Важно: сохраняем RTC сразу при выходе из блока настройки времени.
  // Иначе следующий updateTime() считает старое время из DS1307
  // и затрёт введённые часы/минуты.
  if ((isTimeSettingMode(oldMode) && !isTimeSettingMode(settingMode)) ||
      (oldMode != SET_NONE && settingMode == SET_NONE)) {
    saveTimeIfChanged();
  }

  displayMode = DISP_TIME_IN;
  scrollOffset = 0;
  holdScroll = false;
  quickAlarmViewActive = false;
  quickToggleViewActive = false;
  lastActivityTime = now;

  if (soundEnabled) 
    tone(PIN_BUZZER, 1000, 80);
}

void previousSettingMode(unsigned long now) {
  SettingMode oldMode = settingMode;
  int prev = (int)settingMode - 1;

  if (prev < SET_NONE) prev = SET_HUM_OFFSET;

  settingMode = (SettingMode)prev;

  // При шаге назад тоже сохраняем, если вышли из блока настройки времени.
  if ((isTimeSettingMode(oldMode) && !isTimeSettingMode(settingMode)) ||
      (oldMode != SET_NONE && settingMode == SET_NONE)) {
    saveTimeIfChanged();
  }

  displayMode = DISP_TIME_IN;
  scrollOffset = 0;
  holdScroll = false;
  quickAlarmViewActive = false;
  quickToggleViewActive = false;
  lastActivityTime = now;

  if (soundEnabled) 
    tone(PIN_BUZZER, 800, 80);
}

void processUpDown(bool increment, bool firstPress) {
  // increment = true  — UP;
  // increment = false — DOWN.
  // firstPress нужен для пунктов-переключателей, чтобы они не щёлкали
  // много раз от автоповтора при удержании кнопки.

  if (settingMode == SET_HOURS) {
    if (increment) hours++; else hours--;
    if (hours > 23) hours = 0;
    if (hours < 0) hours = 23;
    seconds = 0;
    timeChanged = true;
  }

  else if (settingMode == SET_MINUTES) {
    if (increment) minutes++; else minutes--;
    if (minutes > 59) minutes = 0;
    if (minutes < 0) minutes = 59;
    seconds = 0;
    timeChanged = true;
  }

  else if (settingMode == SET_YEAR) {
    if (increment) year++; else year--;
    if (year > 99) year = 0;
    if (year < 0) year = 99;
    if (day > daysInMonth(month, year)) day = daysInMonth(month, year);
    seconds = 0;
    timeChanged = true;
  }

  else if (settingMode == SET_MONTH) {
    if (increment) month++; else month--;
    if (month > 12) month = 1;
    if (month < 1) month = 12;
    if (day > daysInMonth(month, year)) day = daysInMonth(month, year);
    seconds = 0;
    timeChanged = true;
  }

  else if (settingMode == SET_DAY) {
    int dim = daysInMonth(month, year);
    if (increment) day++; else day--;
    if (day > dim) day = 1;
    if (day < 1) day = dim;
    seconds = 0;
    timeChanged = true;
  }

  else if (settingMode == SET_SOUND && firstPress) {
    soundEnabled = !soundEnabled;
    eeprom_update_byte_custom(EEPROM_SOUND, soundEnabled ? 1 : 0);
  }

  else if (settingMode == SET_BRIGHTNESS) {
    if (increment) brightness++; else brightness--;
    if (brightness > 7) brightness = 7;
    if (brightness < 0) brightness = 0;
    eeprom_update_byte_custom(EEPROM_BRIGHTNESS, brightness);
    max7219_writeAll(0x0A, brightness);
  }

  else if (settingMode == SET_SCROLL_DURATION) {
    if (increment) scrollDuration++; else scrollDuration--;
    if (scrollDuration > 9) scrollDuration = 9;
    if (scrollDuration < 0) scrollDuration = 0;
    eeprom_update_byte_custom(EEPROM_SCROLL_DUR, scrollDuration);
  }

  else if (settingMode == SET_ANIMATION_STYLE) {
    int st = animationStyle;
    if (increment) st++; else st--;
    if (st > 9) st = 0;
    if (st < 0) st = 9;
    animationStyle = st;
    eeprom_update_byte_custom(EEPROM_ANIM_STYLE, animationStyle);
    scrollOffset = 0;
  }

  else if (settingMode == SET_ALARM_ENABLE && firstPress) {
    alarmEnabled = !alarmEnabled;
    eeprom_update_byte_custom(EEPROM_ALARM_EN, alarmEnabled ? 1 : 0);
  }

  else if (settingMode == SET_ALARM_HOUR) {
    if (increment) alarmHour++; else alarmHour--;
    if (alarmHour > 23) alarmHour = 0;
    if (alarmHour < 0) alarmHour = 23;
    eeprom_update_byte_custom(EEPROM_ALARM_H, alarmHour);
  }

  else if (settingMode == SET_ALARM_MINUTE) {
    if (increment) alarmMinute++; else alarmMinute--;
    if (alarmMinute > 59) alarmMinute = 0;
    if (alarmMinute < 0) alarmMinute = 59;
    eeprom_update_byte_custom(EEPROM_ALARM_M, alarmMinute);
  }

  else if (settingMode == SET_TEMP_OFFSET) {
    if (increment) tempOffsetC++; else tempOffsetC--;
    if (tempOffsetC > 9) tempOffsetC = 9;
    if (tempOffsetC < -9) tempOffsetC = -9;
    writeSignedSetting(EEPROM_TEMP_OFFSET, tempOffsetC);
  }

  else if (settingMode == SET_HUM_OFFSET) {
    if (increment) humOffset++; else humOffset--;
    if (humOffset > 9) humOffset = 9;
    if (humOffset < -9) humOffset = -9;
    writeSignedSetting(EEPROM_HUM_OFFSET, humOffset);
  }
}

// ========= ДИСПЛЕЙ =========
void processColonBlink(unsigned long now) {
  if (now - lastColonBlink >= 500) {
    lastColonBlink = now;
    colonMask = colonMask == 0 ? 3 : 0;
  }
}

void updateDisplay(unsigned long now) {
  if (now - lastFrameTime < FRAME_INTERVAL) return;

  // Поддерживаем стабильный шаг кадров даже при небольших задержках loop().
  do {
    lastFrameTime += FRAME_INTERVAL;
  } while (now - lastFrameTime >= FRAME_INTERVAL);

  if (easterActive) {
    if (now - easterStart >= EASTER_DURATION) {
      easterActive = false;
    } else {
      drawEaster(now);
      return;
    }
  }

  if (quickAlarmViewActive) {
    // Быстрый экран UP живёт только при удержании кнопки.
    // Это убирает мигание/переключение экрана во время долгого нажатия.
    if (!btnUp.stablePressed) {
      quickAlarmViewActive = false;
    } else {
      drawQuickAlarmView(now);
      return;
    }
  }

  if (quickToggleViewActive) {
    if (now - quickToggleViewStart >= QUICK_TOGGLE_DURATION) {
      quickToggleViewActive = false;
    } else {
      drawQuickToggleView();
      return;
    }
  }

  if (settingMode == SET_NONE) {
    animation_mode();
  } else {
    setting_mode();
  }
}

void setting_mode() {
  const byte *dig0 = spaceSymbol;
  const byte *dig1 = spaceSymbol;
  const byte *dig2 = spaceSymbol;
  const byte *dig3 = spaceSymbol;

  // В меню мигание выбранной части делается заменой соответствующих
  // символов на spaceSymbol при включённом colonMask.
  if (settingMode == SET_HOURS) {
    dig0 = digits[hours / 10];
    dig1 = digits[hours % 10];
    dig2 = digits[minutes / 10];
    dig3 = digits[minutes % 10];
    if (colonMask) { dig0 = spaceSymbol; dig1 = spaceSymbol; }
    draw4Chars(dig0, dig1, dig2, dig3, true, false);
  }

  else if (settingMode == SET_MINUTES) {
    dig0 = digits[hours / 10];
    dig1 = digits[hours % 10];
    dig2 = digits[minutes / 10];
    dig3 = digits[minutes % 10];
    if (colonMask) { dig2 = spaceSymbol; dig3 = spaceSymbol; }
    draw4Chars(dig0, dig1, dig2, dig3, true, false);
  }

  else if (settingMode == SET_YEAR) {
    dig0 = digits[2];
    dig1 = digits[0];
    dig2 = digits[year / 10];
    dig3 = digits[year % 10];
    if (colonMask) { dig2 = spaceSymbol; dig3 = spaceSymbol; }
    draw4Chars(dig0, dig1, dig2, dig3, false, false, 16, 8);
  }

  else if (settingMode == SET_MONTH) {
    dig0 = digits[day / 10];
    dig1 = digits[day % 10];
    dig2 = digits[month / 10];
    dig3 = digits[month % 10];
    if (colonMask) { dig2 = spaceSymbol; dig3 = spaceSymbol; }
    draw4Chars(dig0, dig1, dig2, dig3, false, true);
  }

  else if (settingMode == SET_DAY) {
    dig0 = digits[day / 10];
    dig1 = digits[day % 10];
    dig2 = digits[month / 10];
    dig3 = digits[month % 10];
    if (colonMask) { dig0 = spaceSymbol; dig1 = spaceSymbol; }
    draw4Chars(dig0, dig1, dig2, dig3, false, true);
  }

  else if (settingMode == SET_SOUND) {
    dig3 = digits[soundEnabled ? 1 : 0];
    if (colonMask) dig3 = spaceSymbol;
    draw4Chars(iconSound[0], iconSound[1], iconSound[2], dig3, false, false, 16, 8);
  }

  else if (settingMode == SET_BRIGHTNESS) {
    dig3 = digits[brightness];
    if (colonMask) dig3 = spaceSymbol;
    draw4Chars(iconBright[0], iconBright[1], iconBright[2], dig3, false, false, 16, 8);
  }

  else if (settingMode == SET_SCROLL_DURATION) {
    dig3 = digits[scrollDuration];
    if (colonMask) dig3 = spaceSymbol;
    draw4Chars(iconSpeed[0], iconSpeed[1], iconSpeed[2], dig3, false, false, 16, 8);
  }

  else if (settingMode == SET_ANIMATION_STYLE) {
    // Экран AnY + номер режима анимации.
    dig0 = iconAnim[0];
    dig1 = iconAnim[1];
    dig2 = iconAnim[2];
    dig3 = digits[animationStyle];
    if (colonMask) dig3 = spaceSymbol;
    draw4Chars(dig0, dig1, dig2, dig3, false, false, 16, 8);
  }

  else if (settingMode == SET_ALARM_ENABLE) {
    dig3 = digits[alarmEnabled ? 1 : 0];
    if (colonMask) dig3 = spaceSymbol;
    draw4Chars(iconAlarm[0], iconAlarm[1], iconAlarm[2], dig3, false, false, 16, 8);
  }

  else if (settingMode == SET_ALARM_HOUR) {
    dig0 = colonMask ? iconClock[0] : digits[alarmHour / 10];
    dig1 = colonMask ? iconClock[1] : digits[alarmHour % 10];
    dig2 = digits[alarmMinute / 10];
    dig3 = digits[alarmMinute % 10];
    draw4Chars(dig0, dig1, dig2, dig3, true, false);
  }

  else if (settingMode == SET_ALARM_MINUTE) {
    dig0 = digits[alarmHour / 10];
    dig1 = digits[alarmHour % 10];
    dig2 = colonMask ? iconClock[0] : digits[alarmMinute / 10];
    dig3 = colonMask ? iconClock[1] : digits[alarmMinute % 10];
    draw4Chars(dig0, dig1, dig2, dig3, true, false);
  }

  else if (settingMode == SET_TEMP_OFFSET) {
    drawSignedSettingScreen(temperatureSymbol, tempOffsetC, 9);
  }

  else if (settingMode == SET_HUM_OFFSET) {
    drawSignedSettingScreen(humiditySymbol, humOffset, 9);
  }
}

void animation_mode() {
  if (!holdScroll) scrollOffset++;

  unsigned long rows[8];
  buildCurrentScreenRows(rows);

  bool isInMode = (displayMode % 2) == 0;

  if (animationStyle == ANIM_SLIDE) {
    drawSlideAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_VERTICAL) {
    drawVerticalAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_DIAGONAL) {
    drawDiagonalAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_CURTAIN) {
    drawCurtainAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_WIPE) {
    drawWipeAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_CHECKER) {
    drawCheckerAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_WAVE) {
    drawWaveAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_BLINDS) {
    drawBlindsAnimation(rows, isInMode);
  } else if (animationStyle == ANIM_RADAR) {
    drawRadarAnimation(rows, isInMode);
  } else {
    drawSparkleAnimation(rows, isInMode);
  }

  int limit = getAnimationLimit();

  if (isInMode) {
    int holdMultiplier = 1;

    // Экран времени держим дольше, остальные экраны сменяются быстрее.
    if (displayMode == DISP_TIME_IN) {
      holdMultiplier = 4 * (scrollDuration + 1) - 3;
    }

    if (scrollOffset > limit * holdMultiplier) {
      scrollOffset = -20;
      displayMode++;
    }
  } else {
    if (scrollOffset > limit) {
      scrollOffset = 0;
      displayMode++;
      if (displayMode > DISP_HUM_OUT) displayMode = DISP_TIME_IN;
    }
  }
}

int getAnimationLimit() {
  // Лимит — максимальная фаза конкретной анимации.
  // Чем больше лимит, тем дольше длится появление/исчезновение.
  if (animationStyle == ANIM_SLIDE) return 32;
  if (animationStyle == ANIM_VERTICAL) return 8;
  if (animationStyle == ANIM_DIAGONAL) return 40;
  if (animationStyle == ANIM_CURTAIN) return 16;
  if (animationStyle == ANIM_WIPE) return 32;
  if (animationStyle == ANIM_CHECKER) return 20;
  if (animationStyle == ANIM_WAVE) return 46;
  if (animationStyle == ANIM_BLINDS) return 20;
  if (animationStyle == ANIM_RADAR) return 48;
  if (animationStyle == ANIM_SPARKLE) return 32;
  return 32;
}

void buildCurrentScreenRows(unsigned long rows[8]) {
  const byte *dig0;
  const byte *dig1;
  const byte *dig2;
  const byte *dig3;
  getDig(dig0, dig1, dig2, dig3);

  int shift1 = 16;
  int shift2 = 8;

  // Для времени/даты символы немного сдвигаются,
  // чтобы оставить место под двоеточие или точку.
  if (displayMode < DISP_WEEKDAY_IN) {
    shift1 = 17;
    shift2 = 7;
  } else if (displayMode == DISP_TEMP_IN || displayMode == DISP_TEMP_OUT || displayMode == DISP_HUM_IN || displayMode == DISP_HUM_OUT) {
    shift2 = 9;
  }

  for (byte row = 0; row < 8; row++) {
    unsigned long val = make4CharRow(dig0, dig1, dig2, dig3, row, shift1, shift2);

    // Разделитель даты.
    if ((displayMode == DISP_DATE_IN || displayMode == DISP_DATE_OUT) && (row == 6 || row == 7)) {
      val |= ((unsigned long)3 << 15);
    }

    // Двоеточие времени.
    if ((displayMode == DISP_TIME_IN || displayMode == DISP_TIME_OUT) &&
        (row == 1 || row == 2 || row == 5 || row == 6)) {
      val |= ((unsigned long)colonMask << 15);
    }

    rows[row] = val;
  }
}

// ========= РЕЖИМЫ АНИМАЦИИ =========
void drawSlideAnimation(unsigned long rows[8], bool isInMode) {
  for (byte row = 0; row < 8; row++) {
    if (isInMode) max7219_writeRow(row + 1, shiftInFromLeft(rows[row], scrollOffset));
    else max7219_writeRow(row + 1, shiftOutToRight(rows[row], scrollOffset));
  }
}

void drawVerticalAnimation(unsigned long rows[8], bool isInMode) {
  int visible = scrollOffset;
  if (visible < 0) visible = 0;
  if (visible > 8) visible = 8;

  for (byte row = 0; row < 8; row++) {
    bool showRow = isInMode ? (row < visible) : (row >= visible);
    max7219_writeRow(row + 1, showRow ? rows[row] : 0);
  }
}

void drawDiagonalAnimation(unsigned long rows[8], bool isInMode) {
  int phase = scrollOffset;
  if (phase < 0) phase = 0;
  if (phase > 40) phase = 40;

  if (!isInMode) phase = 40 - phase;

  for (byte row = 0; row < 8; row++) {
    unsigned long mask = diagonalMask(row, phase);
    max7219_writeRow(row + 1, rows[row] & mask);
  }
}

void drawCurtainAnimation(unsigned long rows[8], bool isInMode) {
  int visible = scrollOffset;
  if (visible < 0) visible = 0;
  if (visible > 16) visible = 16;

  if (!isInMode) visible = 16 - visible;

  unsigned long mask = centerMask(visible);

  for (byte row = 0; row < 8; row++) {
    max7219_writeRow(row + 1, rows[row] & mask);
  }
}

void drawWipeAnimation(unsigned long rows[8], bool isInMode) {
  int visible = scrollOffset;
  if (visible < 0) visible = 0;
  if (visible > 32) visible = 32;

  if (!isInMode) visible = 32 - visible;

  unsigned long mask = leftMask(visible);

  for (byte row = 0; row < 8; row++) {
    max7219_writeRow(row + 1, rows[row] & mask);
  }
}

void drawCheckerAnimation(unsigned long rows[8], bool isInMode) {
  int phase = scrollOffset / 4;
  if (phase < 0) phase = 0;
  if (phase > 4) phase = 4;

  if (!isInMode) phase = 4 - phase;

  for (byte row = 0; row < 8; row++) {
    unsigned long mask = checkerMask(row, phase);
    max7219_writeRow(row + 1, rows[row] & mask);
  }
}

void drawWaveAnimation(unsigned long rows[8], bool isInMode) {
  for (byte row = 0; row < 8; row++) {
    int localOffset = scrollOffset - row * 2;

    if (isInMode) max7219_writeRow(row + 1, shiftInFromLeft(rows[row], localOffset));
    else max7219_writeRow(row + 1, shiftOutToRight(rows[row], localOffset));
  }
}

void drawBlindsAnimation(unsigned long rows[8], bool isInMode) {
  int phase = scrollOffset;
  if (phase < 0) phase = 0;
  if (phase > 20) phase = 20;

  if (!isInMode) phase = 20 - phase;

  for (byte row = 0; row < 8; row++) {
    unsigned long mask = blindsMask(phase);
    max7219_writeRow(row + 1, rows[row] & mask);
  }
}

void drawRadarAnimation(unsigned long rows[8], bool isInMode) {
  int phase = scrollOffset;
  if (phase < 0) phase = 0;
  if (phase > 48) phase = 48;

  if (!isInMode) phase = 48 - phase;

  for (byte row = 0; row < 8; row++) {
    unsigned long mask = radarMask(row, phase);
    max7219_writeRow(row + 1, rows[row] & mask);
  }
}

void drawSparkleAnimation(unsigned long rows[8], bool isInMode) {
  int threshold = scrollOffset;
  if (threshold < 0) threshold = 0;
  if (threshold > 32) threshold = 32;

  if (!isInMode) threshold = 32 - threshold;

  for (byte row = 0; row < 8; row++) {
    unsigned long mask = sparkleMask(row, threshold);
    max7219_writeRow(row + 1, rows[row] & mask);
  }
}

unsigned long leftMask(int columns) {
  if (columns <= 0) return 0;
  if (columns >= 32) return 0xFFFFFFFFUL;
  return 0xFFFFFFFFUL << (32 - columns);
}

unsigned long centerMask(int halfWidth) {
  if (halfWidth <= 0) return 0;
  if (halfWidth >= 16) return 0xFFFFFFFFUL;

  int leftColumn = 16 - halfWidth;
  int rightColumn = 16 + halfWidth - 1;
  unsigned long mask = 0;

  for (int col = leftColumn; col <= rightColumn; col++) {
    mask |= (0x80000000UL >> col);
  }

  return mask;
}

unsigned long radarMask(byte row, int phase) {
  if (phase <= 0) return 0;
  if (phase >= 48) return 0xFFFFFFFFUL;

  unsigned long mask = 0;

  for (byte col = 0; col < 32; col++) {
    byte score = radarScore(row, col);
    int delta = (int)score - phase;
    if (delta < 0) delta = -delta;

    // Основное изображение проявляется от центра наружу,
    // а узкая кромка работает как движущийся луч радара.
    if (score < phase || delta <= 1) {
      mask |= (0x80000000UL >> col);
    }
  }

  return mask;
}

byte radarScore(byte row, byte col) {
  // Псевдокруговое проявление: радиус + сектор вокруг центра.
  // Без float/atan, чтобы не грузить ATmega328P.
  int dx = (int)col - 15;
  int dy = (int)row - 3;
  int ax = dx < 0 ? -dx : dx;
  int ay = dy < 0 ? -dy : dy;

  // По вертикали всего 8 строк, поэтому масштабируем Y,
  // иначе эффект был бы почти горизонтальным.
  ay *= 4;

  int radius = ax;
  if (ay > radius) radius = ay;

  byte sector = radarSector(dx, dy, ax, ay);
  int score = radius + sector * 3;

  if (score > 47) score = 47;
  return (byte)score;
}

byte radarSector(int dx, int dy, int ax, int ay) {
  // 8 грубых секторов по часовой стрелке от правого направления.
  if (dx >= 0 && dy <= 0) return ax >= ay ? 0 : 1;
  if (dx <  0 && dy <= 0) return ay >  ax ? 2 : 3;
  if (dx <  0 && dy >  0) return ax >= ay ? 4 : 5;
  return ay > ax ? 6 : 7;
}

unsigned long diagonalMask(byte row, int phase) {
  if (phase <= 0) return 0;
  if (phase >= 40) return 0xFFFFFFFFUL;

  unsigned long mask = 0;

  for (byte col = 0; col < 32; col++) {
    if ((int)col + (int)row < phase) {
      mask |= (0x80000000UL >> col);
    }
  }

  return mask;
}

unsigned long blindsMask(int phase) {
  if (phase <= 0) return 0;
  if (phase >= 16) return 0xFFFFFFFFUL;

  unsigned long mask = 0;

  for (byte col = 0; col < 32; col++) {
    byte group = col & 3;
    if (phase >= (int)group * 4 + 1) {
      mask |= (0x80000000UL >> col);
    }
  }

  return mask;
}

unsigned long sparkleMask(byte row, int threshold) {
  if (threshold <= 0) return 0;
  if (threshold >= 32) return 0xFFFFFFFFUL;

  unsigned long mask = 0;

  for (byte col = 0; col < 32; col++) {
    byte score = sparkleScore(row, col);
    if (score < threshold) {
      mask |= (0x80000000UL >> col);
    }
  }

  return mask;
}

byte sparkleScore(byte row, byte col) {
  // Детерминированная псевдослучайная оценка 0..31.
  // Благодаря детерминированности эффект не требует генератора random().
  byte x = col * 17 + row * 29 + 13;
  x ^= x << 3;
  x ^= x >> 5;
  x ^= x << 1;
  return x & 31;
}

unsigned long checkerMask(byte row, int phase) {
  if (phase <= 0) return 0;
  if (phase >= 4) return 0xFFFFFFFFUL;

  unsigned long mask = 0;

  for (byte col = 0; col < 32; col++) {
    if (((col + row) & 3) < phase) {
      mask |= (0x80000000UL >> col);
    }
  }

  return mask;
}

// ========= ВЫБОР СИМВОЛОВ ДЛЯ ЭКРАНОВ =========
void getDig(const byte* &dig0, const byte* &dig1, const byte* &dig2, const byte* &dig3) {
  dig0 = spaceSymbol;
  dig1 = spaceSymbol;
  dig2 = spaceSymbol;
  dig3 = spaceSymbol;

  if (displayMode == DISP_TIME_IN || displayMode == DISP_TIME_OUT) {
    dig0 = digits[hours / 10];
    dig1 = digits[hours % 10];
    dig2 = digits[minutes / 10];
    dig3 = digits[minutes % 10];
  }

  else if (displayMode == DISP_DATE_IN || displayMode == DISP_DATE_OUT) {
    dig0 = digits[day / 10];
    dig1 = digits[day % 10];
    dig2 = digits[month / 10];
    dig3 = digits[month % 10];
  }

  else if (displayMode == DISP_WEEKDAY_IN || displayMode == DISP_WEEKDAY_OUT) {
    weekDay = getDayOfWeek(day, month, year);
    dig0 = spaceSymbol;
    dig3 = spaceSymbol;

    switch (weekDay) {
      case 1: dig1 = weekSym[0]; dig2 = weekSym[1]; break; // ПН
      case 2: dig1 = weekSym[2]; dig2 = weekSym[3]; break; // ВТ
      case 3: dig1 = weekSym[4]; dig2 = weekSym[5]; break; // СР
      case 4: dig1 = weekSym[6]; dig2 = weekSym[3]; break; // ЧТ
      case 5: dig1 = weekSym[0]; dig2 = weekSym[3]; break; // ПТ
      case 6: dig1 = weekSym[4]; dig2 = weekSym[7]; break; // СБ
      case 7: dig1 = weekSym[2]; dig2 = weekSym[4]; break; // ВС
      default: dig1 = errorSymbol; dig2 = errorSymbol; break;
    }
  }

  else if (displayMode == DISP_TEMP_IN || displayMode == DISP_TEMP_OUT) {
    dig0 = temperatureSymbol;

    if (!sensorOk) {
      dig1 = errorSymbol;
      dig2 = errorSymbol;
      dig3 = spaceSymbol;
      return;
    }

    int t = (int)val_t;
    if (t > 99) t = 99;

    if (t < 0) {
      int absT = -t;
      if (absT > 9) absT = 9;
      dig1 = minusSymbol;
      dig2 = digits[absT];
    } else {
      dig1 = digits[t / 10];
      dig2 = digits[t % 10];
    }

    dig3 = degreeSymbol;
  }

  else if (displayMode == DISP_HUM_IN || displayMode == DISP_HUM_OUT) {
    dig0 = humiditySymbol;

    if (!sensorOk) {
      dig1 = errorSymbol;
      dig2 = errorSymbol;
      dig3 = spaceSymbol;
      return;
    }

    int h = (int)val_h;
    if (h < 0) h = 0;
    if (h > 100) h = 100;

    if (h == 100) {
      dig1 = digits[1];
      dig2 = digits[0];
      dig3 = digits[0];
    } else {
      dig1 = digits[h / 10];
      dig2 = digits[h % 10];
      dig3 = percentSymbol;
    }
  }
}

// ========= СЛУЖЕБНЫЕ ЭКРАНЫ =========
void drawQuickAlarmView(unsigned long now) {
  // Экран долгого UP не использует colonMask и не накладывает
  // дополнительные строки поверх времени. Поэтому включённый будильник
  // отображается стабильно, без мерцания.
  if (alarmEnabled) {
    drawAlarmTimeStable(alarmHour, alarmMinute);
  } else {
    // Если будильник выключен, показываем пасхалку только пока пользователь держит UP.
    activateEaster(now);
    // drawEaster(now);
  }
}

void drawAlarmTimeStable(int h, int m) {
  const byte* d0 = digits[h / 10];
  const byte* d1 = digits[h % 10];
  const byte* d2 = digits[m / 10];
  const byte* d3 = digits[m % 10];

  // Двоеточие здесь всегда включено, без мигания colonMask,
  // чтобы быстрый просмотр будильника выглядел спокойно и стабильно.
  for (byte row = 0; row < 8; row++) {
    unsigned long val = make4CharRow(d0, d1, d2, d3, row, 17, 7);

    if (row == 1 || row == 2 || row == 5 || row == 6) {
      val |= ((unsigned long)3 << 15);
    }

    max7219_writeRow(row + 1, val);
  }
}

void drawQuickToggleView() {
  draw4Chars(iconAlarm[0], iconAlarm[1], iconAlarm[2], alarmEnabled ? digits[1] : digits[0], false, false, 16, 8);
}

void drawDisabledMarker() {
  // Две горизонтальные полосы по центру означают, что будильник выключен.
  // Сейчас функция оставлена как заготовка для альтернативного экрана.
  max7219_writeRow(4, 0x000FF000UL);
  max7219_writeRow(5, 0x000FF000UL);
}

void drawSignedSettingScreen(const byte* icon, int value, int maxAbs) {
  int v = value;
  if (v > maxAbs) v = maxAbs;
  if (v < -maxAbs) v = -maxAbs;

  const byte* sign = v < 0 ? minusSymbol : plusSymbol;
  int absV = v < 0 ? -v : v;

  const byte* d2 = digits[(absV / 10) % 10];
  const byte* d3 = digits[absV % 10];

  if (maxAbs <= 9) {
    d2 = spaceSymbol;
  }

  if (colonMask) {
    d2 = spaceSymbol;
    d3 = spaceSymbol;
  }

  draw4Chars(icon, sign, d2, d3, false, false, 16, 8);
}

  // Запуск пасхалки.
void activateEaster(unsigned long now) {
  easterStart = now;
  easterActive = true;
  quickAlarmViewActive = false;
  quickToggleViewActive = false;
}

void drawEaster(unsigned long now) {
  // Каждые 400 мс переключаем кадр глаз.
  int sec = now - easterStart;
  int any = sec % 8000;
  int rest = EASTER_DURATION - sec;

  if (sec < 2000)
    drawEasterIcon(eyeGlasses);  
  else if (any >= 3000 && any < 3500)
    drawEasterIcon(eyeRight);
  else if (any >= 4000 && any < 4500)
    drawEasterIcon(eyeLeft);
  else if (any >= 6000 && any < 6300)
    drawEasterIcon(eyeBending1);
  else if (any >= 6300 && any < 7000)
    drawEasterIcon(eyeBending2);
  else if (any >= 7000 && any < 7300)
    drawEasterIcon(eyeBending1);
  else if (rest >= 800 && rest < 1300)
    drawEasterIcon(eyeMuzzle);  
  else if (rest < 800)
    drawEasterIcon(eyeSmile);  
  else 
    drawEasterIcon(eyeMain);  
}

void drawEasterIcon(byte icon[4][8])
{
  draw4Chars(icon[0], icon[1], icon[2], icon[3], false, false, 16, 8);
}

// ========= НИЗКОУРОВНЕВАЯ ОТРИСОВКА =========
unsigned long make4CharRow(const byte* d0, const byte* d1, const byte* d2, const byte* d3, byte row, int shift1, int shift2) {
  // Собираем одну строку из четырёх 8-битных символов в 32-битное слово.
  // shift1 и shift2 позволяют слегка менять расстояния между символами.
  return ((unsigned long)d0[row] << 24) |
         ((unsigned long)d1[row] << shift1) |
         ((unsigned long)d2[row] << shift2) |
         d3[row];
}

void draw4Chars(const byte* d0, const byte* d1, const byte* d2, const byte* d3, bool colon, bool dot) {
  draw4Chars(d0, d1, d2, d3, colon, dot, 17, 7);
}

void draw4Chars(const byte* d0, const byte* d1, const byte* d2, const byte* d3, bool colon, bool dot, int shift1, int shift2) {
  for (byte row = 0; row < 8; row++) {
    unsigned long val = make4CharRow(d0, d1, d2, d3, row, shift1, shift2);

    if (colon && (row == 1 || row == 2 || row == 5 || row == 6)) {
      val |= ((unsigned long)colonMask << 15);
    }

    if (dot && (row == 6 || row == 7)) {
      val |= ((unsigned long)3 << 15);
    }

    max7219_writeRow(row + 1, val);
  }
}

unsigned long shiftInFromLeft(unsigned long value, int offset) {
  // Появление слева: сначала пусто, затем всё больше правой части value.
  if (offset <= 0) return 0;
  if (offset >= 32) return value;
  return value >> (32 - offset);
}

unsigned long shiftOutToRight(unsigned long value, int offset) {
  // Уход вправо: изображение сдвигается в сторону старших потерь.
  if (offset <= 0) return value;
  if (offset >= 32) return 0;
  return value << offset;
}

void clearDisplay() {
  for (byte row = 1; row <= 8; row++) {
    max7219_writeRow(row, 0);
  }
}

// ========= MAX7219 =========
void max7219_writeAll(byte reg, byte data) {
  // Записывает один и тот же регистр во все MAX7219 цепочки.
  PORTD &= ~(1 << PIN_CS);

  for (byte i = 0; i < DEVICES; i++) {
    max7219_sendPair(reg, data);
  }

  PORTD |= (1 << PIN_CS);
}

void max7219_writeRow(byte row, unsigned long data) {
  // MAX7219 ждёт байт для каждой матрицы.
  // displayData содержит всю строку дисплея, а дальше она режется по 8 бит.
  uint64_t displayData = (uint32_t)data;

  PORTD &= ~(1 << PIN_CS);

  for (int8_t device = DEVICES - 1; device >= 0; device--) {
    byte shift = device * 8;
    max7219_sendPair(row, (byte)(displayData >> shift));
  }

  PORTD |= (1 << PIN_CS);
}

void max7219_sendPair(byte reg, byte data) {
  max7219_sendByte(reg);
  max7219_sendByte(data);
}

void max7219_sendByte(byte value) {
  // Программная отправка байта в MAX7219, старший бит первым.
  for (int8_t i = 7; i >= 0; i--) {
    PORTD &= ~(1 << PIN_CLK);

    if ((value >> i) & 1) PORTD |= (1 << PIN_DIN);
    else PORTD &= ~(1 << PIN_DIN);

    PORTD |= (1 << PIN_CLK);
  }

  PORTD &= ~(1 << PIN_CLK);
  PORTD |= (1 << PIN_DIN);
}

// ========= EEPROM =========
unsigned char eeprom_read_byte_custom(unsigned int addr) {
  // Низкоуровневое чтение EEPROM без подключения EEPROM.h.
  while (EECR & (1 << EEPE));
  EEAR = addr;
  EECR |= (1 << EERE);
  return EEDR;
}

void eeprom_write_byte_custom(unsigned int addr, unsigned char data) {
  // Запись EEPROM должна быть атомарной:
  // запрещаем прерывания только на критическую последовательность EEMPE/EEPE.
  while (EECR & (1 << EEPE));

  uint8_t oldSREG = SREG;
  cli();

  EEAR = addr;
  EEDR = data;
  EECR |= (1 << EEMPE);
  EECR |= (1 << EEPE);

  SREG = oldSREG;
}

void eeprom_update_byte_custom(unsigned int addr, unsigned char data) {
  // update-логика экономит ресурс EEPROM:
  // запись выполняется только при изменении значения.
  if (eeprom_read_byte_custom(addr) != data) {
    eeprom_write_byte_custom(addr, data);
  }
}

int readSignedSetting(unsigned int addr, int def, int minVal, int maxVal) {
  // Отрицательные настройки храним как value + 50.
  // 255 считаем пустой EEPROM и заменяем значением по умолчанию.
  byte raw = eeprom_read_byte_custom(addr);

  if (raw == 255) {
    writeSignedSetting(addr, def);
    return def;
  }

  int value = (int)raw - 50;

  if (value < minVal || value > maxVal) {
    writeSignedSetting(addr, def);
    return def;
  }

  return value;
}

void writeSignedSetting(unsigned int addr, int value) {
  int encoded = value + 50;
  if (encoded < 0) encoded = 0;
  if (encoded > 250) encoded = 250;
  eeprom_update_byte_custom(addr, (byte)encoded);
}

// ========= ВСПОМОГАТЕЛЬНЫЕ ФУНКЦИИ =========
int getDayOfWeek(int d, int m, int y) {
  // Формула возвращает день недели для даты 2000+y.
  // Результат приводится к формату:
  //   1 = понедельник, ..., 7 = воскресенье.
  int fullYear = 2000 + y;
  int a = (14 - m) / 12;
  int yy = fullYear - a;
  int mm = m + 12 * a - 2;
  int w = (d + yy + yy / 4 + (31 * mm) / 12 + 6) % 7;

  if (w == 0) return 7;
  return w;
}

int daysInMonth(int m, int y) {
  // Для диапазона 2000..2099 достаточно проверки y % 4.
  // В этом диапазоне нет исключений столетий, кроме 2100, который недостижим.
  if (m == 2) return (y % 4 == 0) ? 29 : 28;
  if (m == 4 || m == 6 || m == 9 || m == 11) return 30;
  return 31;
}

void softReset() {
  // Мягкая перезагрузка через watchdog.
  wdt_enable(WDTO_15MS);
  while (1) {}
}
