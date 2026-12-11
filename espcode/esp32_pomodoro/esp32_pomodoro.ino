#include <Adafruit_GFX.h>
#include <Adafruit_SH110X.h>
#include <HTTPClient.h>
#include <NimBLEDevice.h> // iPhone Bluetooth time (ble_time.ino)
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <esp_arduino_version.h>
#include <esp_wifi.h>
#include <time.h>

#include "secrets.h" // WIFI_SSID, WIFI_PASS, SUPABASE_URL, SUPABASE_KEY

// ================= USER CONFIGURATION =================
#define BUZZER_CLICK_DUTY 44
#define BUZZER_ALARM_DUTY 64

#define RESET_PROMPT_TIMEOUT_MS 6000UL
#define ALARM_SILENCE_TIMEOUT_MS 90000UL
// Paused LED breathing: one slow breath every 4 s, 3%..30% brightness
#define LED_BREATH_PERIOD_MS 4000UL
#define LED_BREATH_MIN 0.03f
#define LED_BREATH_MAX 0.30f
// Alarm volume steps (PWM duty) - starts soft, gets louder if ignored
#define ALARM_DUTY_SOFT 16
#define ALARM_DUTY_MED 36
#define OLED_DIM_TIMEOUT_MS 60000UL
#define BREAK_HOLD_ADJUST_MS 700UL

#define BREAK_MIN_FLOOR_SECS (5 * 60)
#define BREAK_MAX_CAP_SECS (45 * 60)
#define BREAK_STEP_SECS (5 * 60)

// Work session knob limits (minutes). Starts at 25; knob can only raise it (25-90).
#define WORK_MIN_MINUTES 25 // never below the standard 25-min Pomodoro
#define WORK_MAX_MINUTES 90
#define WORK_STEP_MINUTES 5

// Hourly Reminder: 1.5 seconds duration
#define HOURLY_CHIME_DURATION_MS 1500UL

const char *TZ_INFO = "BST-6";
const char *NTP_SERVER_1 = "bd.pool.ntp.org";
const char *NTP_SERVER_2 = "time.google.com";
const char *NTP_SERVER_3 = "pool.ntp.org";

// ---------- Power / Stability Tuning ----------
#define CPU_MHZ 80
#define WIFI_TX_POWER WIFI_POWER_11dBm
#define LOOP_DELAY_MS 15 // knob uses interrupts, so a longer idle delay is safe & runs cooler
#define CLOUD_HEARTBEAT_SECS 60
#define CONTRAST_NORMAL 70
#define CONTRAST_DIM 40
#define DEBUG_SERIAL 1

#define RECONNECT_BACKOFF_MIN 20000UL
#define RECONNECT_BACKOFF_MAX 60000UL
#define MAX_PERSISTENT_LOGS 10

#define ENCODER_STEPS_PER_CLICK 4
// ======================================================

#if DEBUG_SERIAL
#define LOGF(...) Serial.printf(__VA_ARGS__)
#else
#define LOGF(...)                                                              \
  do {                                                                         \
  } while (0)
#endif

// --- Hardware Pin Definitions ---
#define OLED_SDA_PIN 13
#define OLED_SCL_PIN 14

#define ENC_CLK_PIN 32
#define ENC_DT_PIN 33

#define START_BTN_PIN                                                          \
  27 // Yellow Button: Run / Hold (Pomodoro entry from Clock)
#define RESET_BTN_PIN                                                          \
  18 // Rotary Knob Click: Reset / Cancel (Special entry & Start in Setting)
#define MODE_BTN_PIN 26 // Black Button: Mode Cycle

#define BUZZER_PIN 25

// RGB Module Connections (Keyes K851261)
#define LED_RED_PIN 4    // R
#define LED_GREEN_PIN 16 // G
#define LED_BLUE_PIN 5   // B
#define LED_COMMON_ANODE                                                       \
  true // True if 'V' is connected to 3V3; False if connected to GND

// ======================================================
// --- TYPE DEFINITIONS (BEFORE ANY FUNCTIONS) ---
// ======================================================

enum DisplayMode { MODE_POMODORO, MODE_CLOCK, MODE_SPECIAL };
enum PomodoroState {
  STATE_WORK = 0,
  STATE_SHORT_BREAK = 1,
  STATE_LONG_BREAK = 2
};

enum SyncAction { ACTION_UPDATE_STATE, ACTION_LOG_SESSION };

struct SyncMessage {
  SyncAction action;
  char phase[16];
  bool running;
  uint32_t remaining;
  uint32_t total;
  uint8_t count;
  uint32_t durationMins;
  char completedAt[24];
};

struct ToneStep {
  uint16_t freq;
  uint8_t duty;
  uint16_t durationMs;
};

struct Button {
  uint8_t pin;
  int lastReading;
  int state;
  uint32_t lastChange;
};

// ======================================================
// --- GLOBAL HARDWARE & STATE OBJECTS ---
// ======================================================

Adafruit_SH1106G display = Adafruit_SH1106G(128, 64, &Wire, -1);
Preferences prefs;
Preferences logPrefs;
SemaphoreHandle_t logMutex = nullptr; // guards logPrefs (used from both cores)
bool oledFound = false;
bool isDisplayDimmed = false;
volatile bool needResync = false;

volatile int16_t encoderDelta = 0;
volatile int8_t encSubSteps = 0;

void IRAM_ATTR onEncoderChange() {
  static uint8_t encState = 0;
  static const int8_t encTable[16] = {0,  -1, 1, 0, 1, 0, 0,  -1,
                                      -1, 0,  0, 1, 0, 1, -1, 0};

  uint8_t currentPins =
      ((digitalRead(ENC_CLK_PIN) << 1) | digitalRead(ENC_DT_PIN)) & 0x03;
  encState = ((encState << 2) | currentPins) & 0x0F;
  int8_t movement = encTable[encState];

  if (movement != 0) {
    encSubSteps += movement;
    if (encSubSteps >= ENCODER_STEPS_PER_CLICK) {
      encoderDelta++;
      encSubSteps = 0;
    } else if (encSubSteps <= -ENCODER_STEPS_PER_CLICK) {
      encoderDelta--;
      encSubSteps = 0;
    }
  }
}

DisplayMode currentDisplayMode = MODE_CLOCK;

// Work duration is user-adjustable with the knob (saved to flash as "work_min")
uint8_t workMinutes = 25;
#define DURATION_WORK ((uint32_t)workMinutes * 60UL)
const uint32_t DURATION_SHORT_BREAK = 5 * 60;
const uint32_t DURATION_LONG_BREAK = 15 * 60;

PomodoroState currentState = STATE_WORK;

bool isRunning = false;
bool isAlarming = false;
bool isAlarmSilenced = false;
bool isConfirmingReset = false;
uint32_t remainingSeconds = 25 * 60;
uint32_t totalPhaseSeconds = 25 * 60;
uint8_t pomodoroCount = 0;

bool resetBreakHoldActive = false;
bool resetBreakLongTriggered = false;
uint32_t resetBreakPressStart = 0;

bool activeTimerIsSpecial = false;
bool isSpecialSetting = false;
uint8_t specialMinutes = 25;
uint32_t specialRemainingSeconds = 25 * 60;
uint32_t specialTotalSeconds = 25 * 60;

bool dialDirty = false;
uint32_t lastDialTurnTime = 0;

uint32_t lastTick = 0;
uint32_t lastActivityMillis = 0;
uint32_t resetPromptStartMillis = 0;
uint32_t alarmStartMillis = 0;
int lastDrawnSecond = -1;
uint32_t lastClockSyncRetry = 0;

bool bootWifiConnected = false; // WiFi joined during setup() (ble_time.ino)

// --- Hourly Reminder State ---
bool isHourlyChimeActive = false;
uint32_t hourlyChimeStart = 0;
int lastChimedHour = -1;

const uint8_t MAX_TONE_STEPS = 4;
ToneStep toneSeq[MAX_TONE_STEPS];
uint8_t toneStepCount = 0;
uint8_t toneStepIndex = 0;
uint32_t toneStepStart = 0;
bool toneSeqActive = false;

enum { BTN_START = 0, BTN_RESET = 1, BTN_MODE = 2 };
const uint32_t debounceDelay = 50;

Button buttons[3] = {{START_BTN_PIN, HIGH, HIGH, 0},
                     {RESET_BTN_PIN, HIGH, HIGH, 0},
                     {MODE_BTN_PIN, HIGH, HIGH, 0}};

QueueHandle_t syncQueue = nullptr;
static WiFiClientSecure secureClient;
static HTTPClient httpClient;

// --- RGB PWM Driver ---
void setRgbColor(uint8_t r, uint8_t g, uint8_t b) {
  uint8_t rVal = LED_COMMON_ANODE ? (255 - r) : r;
  uint8_t gVal = LED_COMMON_ANODE ? (255 - g) : g;
  uint8_t bVal = LED_COMMON_ANODE ? (255 - b) : b;

  analogWrite(LED_RED_PIN, rVal);
  analogWrite(LED_GREEN_PIN, gVal);
  analogWrite(LED_BLUE_PIN, bVal);
}

// Master LED State Router
void updateOutputs() {
  // 1. Timer Finished Alarm Strobe (Highest Priority)
  if (isAlarming && isAlarmSilenced) {
    // Alarm went quiet after 90 s: calm breathing until Yellow is pressed
    breatheLed(activeTimerIsSpecial ? 255 : 0,
               activeTimerIsSpecial ? 180 : (currentState == STATE_WORK ? 255 : 40),
               (activeTimerIsSpecial || currentState == STATE_WORK) ? 0 : 255);
    return;
  }
  if (isAlarming) {
    isHourlyChimeActive = false; // Kill hourly chime immediately
    static uint32_t lastBlink = 0;
    static uint8_t colorStep = 0;
    if (millis() - lastBlink >= 180) {
      lastBlink = millis();
      colorStep = (colorStep + 1) % 4;
    }
    switch (colorStep) {
    case 0:
      setRgbColor(255, 0, 0);
      break; // Red
    case 1:
      setRgbColor(255, 200, 0);
      break; // Yellow
    case 2:
      setRgbColor(255, 0, 255);
      break; // Magenta
    case 3:
      setRgbColor(0, 255, 255);
      break; // Cyan
    }
    return;
  }

  // 2. Hourly Reminder Rainbow Strobe (1.5 seconds)
  if (isHourlyChimeActive) {
    if (millis() - hourlyChimeStart >= HOURLY_CHIME_DURATION_MS) {
      isHourlyChimeActive = false;
    } else {
      uint8_t step = ((millis() - hourlyChimeStart) / 100) % 6;
      switch (step) {
      case 0:
        setRgbColor(255, 0, 0);
        break; // Red
      case 1:
        setRgbColor(0, 255, 0);
        break; // Green
      case 2:
        setRgbColor(0, 40, 255);
        break; // Royal Blue
      case 3:
        setRgbColor(255, 200, 0);
        break; // Yellow
      case 4:
        setRgbColor(0, 255, 255);
        break; // Cyan
      case 5:
        setRgbColor(255, 0, 255);
        break; // Magenta
      }
      return;
    }
  }

  // 3. Active Timer Colors
  if (isRunning) {
    if (activeTimerIsSpecial) {
      setRgbColor(255, 180, 0); // Solid Yellow / Amber for Special Timer
    } else if (currentState == STATE_WORK) {
      setRgbColor(0, 255, 0); // Solid GREEN for Work Focus
    } else {
      setRgbColor(0, 40, 255); // Solid ROYAL BLUE for Break / Rest
    }
    return;
  }

  // 4. Paused mid-session: slow, dim "breathing" in the session's colour
  if (sessionIsPaused()) {
    if (activeTimerIsSpecial)
      breatheLed(255, 180, 0);
    else if (currentState == STATE_WORK)
      breatheLed(0, 255, 0);
    else
      breatheLed(0, 40, 255);
    return;
  }

  // 5. OFF when idle (clock mode, or a session that has not started yet)
  setRgbColor(0, 0, 0);
}

// Slow, dim "breathing" of a colour (one breath per LED_BREATH_PERIOD_MS)
void breatheLed(uint8_t r, uint8_t g, uint8_t b) {
  float phase = (float)(millis() % LED_BREATH_PERIOD_MS) / LED_BREATH_PERIOD_MS;
  float wave = 0.5f - 0.5f * cosf(phase * 2.0f * PI); // 0..1..0
  float level = LED_BREATH_MIN + (LED_BREATH_MAX - LED_BREATH_MIN) * wave * wave;
  setRgbColor(r * level, g * level, b * level);
}

// True when the active timer was started and is now paused (not finished,
// not a fresh untouched session, not the Special set-up screen).
bool sessionIsPaused() {
  if (isRunning || isAlarming)
    return false;
  if (activeTimerIsSpecial)
    return !isSpecialSetting && specialRemainingSeconds > 0 &&
           specialRemainingSeconds < specialTotalSeconds;
  return remainingSeconds > 0 && remainingSeconds < totalPhaseSeconds;
}

// --- Offline session-log store (flash) ---
// Called from loop() (core 1) and the Supabase worker (core 0), so every
// read-modify-write of the "count" + slot keys is done under logMutex.
static void lockLogs() {
  if (logMutex)
    xSemaphoreTake(logMutex, portMAX_DELAY);
}
static void unlockLogs() {
  if (logMutex)
    xSemaphoreGive(logMutex);
}

uint8_t pendingLogCount() {
  lockLogs();
  uint8_t c = logPrefs.getUChar("count", 0);
  unlockLogs();
  return c;
}

void persistLogToFlash(const SyncMessage &msg) {
  lockLogs();
  uint8_t count = logPrefs.getUChar("count", 0);
  if (count >= MAX_PERSISTENT_LOGS) {
    for (uint8_t i = 1; i < count; i++) {
      char oldKey[8], newKey[8];
      snprintf(oldKey, sizeof(oldKey), "l_%u", i);
      snprintf(newKey, sizeof(newKey), "l_%u", i - 1);
      SyncMessage temp;
      if (logPrefs.getBytes(oldKey, &temp, sizeof(SyncMessage)) > 0) {
        logPrefs.putBytes(newKey, &temp, sizeof(SyncMessage));
      }
    }
    count--;
  }
  char key[8];
  snprintf(key, sizeof(key), "l_%u", count);
  logPrefs.putBytes(key, &msg, sizeof(SyncMessage));
  logPrefs.putUChar("count", count + 1);
  unlockLogs();
}

bool popLogFromFlash(SyncMessage *outMsg) {
  lockLogs();
  uint8_t count = logPrefs.getUChar("count", 0);
  bool ok = (count > 0) &&
            (logPrefs.getBytes("l_0", outMsg, sizeof(SyncMessage)) > 0);
  unlockLogs();
  return ok;
}

// Removes the oldest log, but only if it is still the one we just uploaded.
// (If the store overflowed meanwhile, that entry was already dropped and the
// new l_0 is a different, not-yet-sent log that must be kept.)
void removeOldestLogFromFlash(const SyncMessage &sent) {
  lockLogs();
  uint8_t count = logPrefs.getUChar("count", 0);
  SyncMessage head;
  if (count == 0 ||
      logPrefs.getBytes("l_0", &head, sizeof(SyncMessage)) == 0 ||
      memcmp(&head, &sent, sizeof(SyncMessage)) != 0) {
    unlockLogs();
    return;
  }
  for (uint8_t i = 1; i < count; i++) {
    char oldKey[8], newKey[8];
    snprintf(oldKey, sizeof(oldKey), "l_%u", i);
    snprintf(newKey, sizeof(newKey), "l_%u", i - 1);
    SyncMessage temp;
    if (logPrefs.getBytes(oldKey, &temp, sizeof(SyncMessage)) > 0) {
      logPrefs.putBytes(newKey, &temp, sizeof(SyncMessage));
    }
  }
  char lastKey[8];
  snprintf(lastKey, sizeof(lastKey), "l_%u", count - 1);
  logPrefs.remove(lastKey);
  logPrefs.putUChar("count", count - 1);
  unlockLogs();
}

const char *getPhaseName(PomodoroState state) {
  switch (state) {
  case STATE_WORK:
    return "WORK";
  case STATE_SHORT_BREAK:
    return "SHORT_BREAK";
  case STATE_LONG_BREAK:
    return "LONG_BREAK";
  default:
    return "WORK";
  }
}

uint32_t getDurationForState(PomodoroState state) {
  switch (state) {
  case STATE_WORK:
    return DURATION_WORK;
  case STATE_SHORT_BREAK:
    return DURATION_SHORT_BREAK;
  case STATE_LONG_BREAK:
    return DURATION_LONG_BREAK;
  default:
    return DURATION_WORK;
  }
}

// Start internet time (SNTP). Workaround for an ESP32 core 3.3 bug: the first
// DNS lookup after the IP state changes calls dns_clear_cache(), which runs
// any DNS callback SNTP still has pending on the *calling* task -> lwIP
// "Required to lock TCPIP core" assert and a reboot (seen when the Supabase
// worker's first HTTPS request raced NTP at boot). So do that first lookup
// here, while SNTP has nothing in flight, and only then start SNTP.
bool ntpStarted = false;
void startInternetTime() {
  IPAddress ip;
  WiFi.hostByName(NTP_SERVER_1, ip);
  configTzTime(TZ_INFO, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
  ntpStarted = true;
}

bool getClock(struct tm *out) {
  time_t now = time(nullptr);
  if (now < 1700000000L)
    return false;
  localtime_r(&now, out);
  return true;
}

void getUtcIsoTimestamp(char *buf, size_t len) {
  time_t now = time(nullptr);
  if (now < 1700000000L) {
    buf[0] = '\0';
    return;
  }
  struct tm utcTm;
  gmtime_r(&now, &utcTm);
  strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &utcTm);
}

void initBuzzerPWM() {
#if defined(ESP_ARDUINO_VERSION_MAJOR) &&                                      \
    ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
  ledcAttach(BUZZER_PIN, 2000, 8);
  ledcWrite(BUZZER_PIN, 0);
#else
  ledcSetup(0, 2000, 8);
  ledcAttachPin(BUZZER_PIN, 0);
  ledcWrite(0, 0);
#endif
}

void setBuzzerTone(unsigned int freq, uint8_t duty = BUZZER_CLICK_DUTY) {
  if (freq == 0) {
    stopBuzzer();
    return;
  }
#if defined(ESP_ARDUINO_VERSION_MAJOR) &&                                      \
    ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
  ledcChangeFrequency(BUZZER_PIN, freq, 8);
  ledcWrite(BUZZER_PIN, duty);
#else
  ledcWriteTone(0, freq);
  ledcWrite(0, duty);
#endif
}

void stopBuzzer() {
#if defined(ESP_ARDUINO_VERSION_MAJOR) &&                                      \
    ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
  ledcWrite(BUZZER_PIN, 0);
#else
  ledcWrite(0, 0);
#endif
}

void startToneSequence(const ToneStep *steps, uint8_t count) {
  if (count == 0 || count > MAX_TONE_STEPS)
    return;
  for (uint8_t i = 0; i < count; i++) {
    toneSeq[i] = steps[i];
  }
  toneStepCount = count;
  toneStepIndex = 0;
  toneStepStart = millis();
  toneSeqActive = true;

  if (toneSeq[0].freq > 0) {
    setBuzzerTone(toneSeq[0].freq, toneSeq[0].duty);
  } else {
    stopBuzzer();
  }
}

void updateBuzzerSequencer() {
  if (!toneSeqActive)
    return;

  if (millis() - toneStepStart >= toneSeq[toneStepIndex].durationMs) {
    toneStepIndex++;
    if (toneStepIndex >= toneStepCount) {
      stopBuzzer();
      toneSeqActive = false;
    } else {
      toneStepStart = millis();
      if (toneSeq[toneStepIndex].freq > 0) {
        setBuzzerTone(toneSeq[toneStepIndex].freq, toneSeq[toneStepIndex].duty);
      } else {
        stopBuzzer();
      }
    }
  }
}

// Stops the hourly chime early AND restores the normal LED colour
// (otherwise the LED could stay frozen on a rainbow colour).
void cancelHourlyChime() {
  if (isHourlyChimeActive) {
    isHourlyChimeActive = false;
    updateOutputs();
  }
}

void playButtonClickBeep() {
  // Timer interactions cancel the hourly chime immediately
  cancelHourlyChime();
  static const ToneStep seq[] = {{2400, BUZZER_CLICK_DUTY, 35}};
  startToneSequence(seq, 1);
}

void playBreakDecreaseBeep() {
  cancelHourlyChime();
  static const ToneStep seq[] = {{1800, BUZZER_CLICK_DUTY, 40},
                                 {1300, BUZZER_CLICK_DUTY, 50}};
  startToneSequence(seq, 2);
}

void playResetPromptBeepBeep() {
  cancelHourlyChime();
  static const ToneStep seq[] = {
      {2000, BUZZER_CLICK_DUTY, 60}, {0, 0, 50}, {2000, BUZZER_CLICK_DUTY, 60}};
  startToneSequence(seq, 3);
}

void playResetConfirmedBeep() {
  cancelHourlyChime();
  static const ToneStep seq[] = {{2000, BUZZER_CLICK_DUTY, 50},
                                 {1200, BUZZER_CLICK_DUTY, 80}};
  startToneSequence(seq, 2);
}

void triggerHourlyReminder() {
  // Timers have higher priority: do not sound hourly chime if alarm or reset
  // prompt is active
  if (isAlarming || isConfirmingReset)
    return;

  isHourlyChimeActive = true;
  hourlyChimeStart = millis();

  // 1.5s gentle two-tone chime (A6 -> E7)
  static const ToneStep chimeSeq[] = {{1760, BUZZER_CLICK_DUTY, 90},
                                      {0, 0, 50},
                                      {2637, BUZZER_CLICK_DUTY, 150}};
  startToneSequence(chimeSeq, 3);
  LOGF("[CHIME] Hourly reminder triggered (1.5s)!\n");
}

void wakeDisplay() {
  lastActivityMillis = millis();
  if (isDisplayDimmed && oledFound) {
    display.setContrast(CONTRAST_NORMAL);
    isDisplayDimmed = false;
  }
}

void saveCheckpoint() {
  prefs.putUChar("state", (uint8_t)currentState);
  prefs.putUChar("count", pomodoroCount);
  prefs.putUInt("rem", remainingSeconds);
  prefs.putUInt("tot", totalPhaseSeconds);
  prefs.putUChar("work_min", workMinutes);
  prefs.putUChar("spec_min", specialMinutes);
  prefs.putUInt("spec_rem", specialRemainingSeconds);
  prefs.putBool("in_spec", activeTimerIsSpecial && !isSpecialSetting);
}

void loadCheckpoint() {
  uint8_t savedState = prefs.getUChar("state", (uint8_t)STATE_WORK);
  if (savedState > 2)
    savedState = 0;

  currentState = (PomodoroState)savedState;

  // Saved default work length (must be loaded before getDurationForState)
  workMinutes = prefs.getUChar("work_min", 25);
  if (workMinutes < WORK_MIN_MINUTES || workMinutes > WORK_MAX_MINUTES ||
      (workMinutes % WORK_STEP_MINUTES != 0)) {
    workMinutes = 25;
  }

  uint32_t defaultTotal = getDurationForState(currentState);

  // Restore a knob-adjusted phase length if it is within that phase's limits
  bool isBreak =
      (currentState == STATE_SHORT_BREAK || currentState == STATE_LONG_BREAK);
  uint32_t minTot = isBreak ? BREAK_MIN_FLOOR_SECS : WORK_MIN_MINUTES * 60UL;
  uint32_t maxTot = isBreak ? BREAK_MAX_CAP_SECS : WORK_MAX_MINUTES * 60UL;
  uint32_t savedTot = prefs.getUInt("tot", defaultTotal);
  if (savedTot >= minTot && savedTot <= maxTot && (savedTot % 300 == 0)) {
    totalPhaseSeconds = savedTot;
  } else {
    totalPhaseSeconds = defaultTotal;
  }

  pomodoroCount = prefs.getUChar("count", 0);
  if (currentState == STATE_LONG_BREAK) {
    if (pomodoroCount > 4)
      pomodoroCount = 4;
  } else {
    if (pomodoroCount >= 4)
      pomodoroCount = 0;
  }

  remainingSeconds = prefs.getUInt("rem", totalPhaseSeconds);
  if (remainingSeconds == 0) {
    // The phase had finished (and was logged) before the reboot, but Yellow
    // wasn't pressed yet: move on to the next phase, paused.
    if (currentState == STATE_WORK) {
      pomodoroCount++;
      if (pomodoroCount >= 4) {
        currentState = STATE_LONG_BREAK;
        totalPhaseSeconds = DURATION_LONG_BREAK;
      } else {
        currentState = STATE_SHORT_BREAK;
        totalPhaseSeconds = DURATION_SHORT_BREAK;
      }
    } else {
      if (currentState == STATE_LONG_BREAK || pomodoroCount >= 4)
        pomodoroCount = 0;
      currentState = STATE_WORK;
      totalPhaseSeconds = DURATION_WORK;
    }
    remainingSeconds = totalPhaseSeconds;
  } else if (remainingSeconds > totalPhaseSeconds) {
    remainingSeconds = totalPhaseSeconds;
  }

  specialMinutes = prefs.getUChar("spec_min", 25);
  if (specialMinutes < 5 || specialMinutes > 60 || (specialMinutes % 5 != 0)) {
    specialMinutes = 25;
  }
  specialTotalSeconds = (uint32_t)specialMinutes * 60;

  specialRemainingSeconds = prefs.getUInt("spec_rem", specialTotalSeconds);
  // spec_rem == 0: the Special session finished (and was logged) before the
  // reboot - don't resume it.
  bool specialFinished = (specialRemainingSeconds == 0);
  if (specialRemainingSeconds > specialTotalSeconds || specialFinished) {
    specialRemainingSeconds = specialTotalSeconds;
  }

  bool wasInSpecial = prefs.getBool("in_spec", false) && !specialFinished;
  activeTimerIsSpecial = wasInSpecial;
  isSpecialSetting = false;

  currentDisplayMode = MODE_CLOCK;
  isAlarming = false;
  isAlarmSilenced = false;
  isConfirmingReset = false;
  isRunning = false;
}

void drawCentered(const char *text, int y, uint8_t size = 1) {
  int len = strlen(text);
  int pxWidth = (len * 6 * size) - size;
  int x = (126 - pxWidth) / 2;
  if (x < 2)
    x = 2;
  display.setTextSize(size);
  display.setCursor(x, y);
  display.print(text);
}

void safeDisplayFlush() {
  if (!oledFound)
    return;
  display.oled_command(0x40);
  display.oled_command(0xD3);
  display.oled_command(0x00);
  display.display();
}

void renderBootScreen(const char *line1, const char *line2) {
  if (!oledFound)
    return;
  display.clearDisplay();
  drawCentered("FOCUS HUD", 10, 1);
  display.drawFastHLine(14, 22, 98, SH110X_WHITE);
  drawCentered(line1, 30, 1);
  if (line2 && strlen(line2) > 0) {
    drawCentered(line2, 43, 1);
  }
  safeDisplayFlush();
}

void queueStateSync();
void queueSessionLog(const char *phaseName, uint32_t mins);
void updateOledDisplay();
void renderClockDisplay();
void adjustBreakTimeFast(int deltaMinutes);
void adjustWorkTime(int deltaMinutes);

void setup() {
  setCpuFrequencyMhz(CPU_MHZ);
#if DEBUG_SERIAL
  Serial.begin(115200);
  delay(100);
#endif

  initBuzzerPWM();

  // Initialize RGB LED Pins
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_BLUE_PIN, OUTPUT);
  setRgbColor(0, 0, 0); // Start OFF

  pinMode(START_BTN_PIN, INPUT_PULLUP);
  pinMode(RESET_BTN_PIN, INPUT_PULLUP);
  pinMode(MODE_BTN_PIN, INPUT_PULLUP);

  pinMode(ENC_CLK_PIN, INPUT_PULLUP);
  pinMode(ENC_DT_PIN, INPUT_PULLUP);

  attachInterrupt(digitalPinToInterrupt(ENC_CLK_PIN), onEncoderChange, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ENC_DT_PIN), onEncoderChange, CHANGE);

  logMutex = xSemaphoreCreateMutex();
  prefs.begin("pomodoro", false);
  logPrefs.begin("p_logs", false);
  loadCheckpoint();
  loadWatchFacePrefs();

  // 400kHz Fast I2C Bus for Zero Frame Lag
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN);
  Wire.setClock(400000);
  Wire.setTimeOut(30);
  delay(30);

  oledFound = display.begin(0x3C, true);
  if (!oledFound) {
    LOGF("[ERROR] SH1106 OLED not found at 0x3C!\n");
  } else {
    display.setRotation(2);
    display.setContrast(CONTRAST_NORMAL);
    display.setTextColor(SH110X_WHITE);
  }

  renderBootScreen("CONNECTING WIFI", WIFI_SSID);

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  // Let the WiFi driver retry right away if the first attempt fails (the
  // background worker's 20-60s backoff is only a fallback)
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setTxPower(WIFI_TX_POWER);
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  setenv("TZ", TZ_INFO, 1); // local time works before NTP (iPhone BT time)
  tzset();

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 10) {
    delay(400);
    attempts++;
  }
  bootWifiConnected = (WiFi.status() == WL_CONNECTED);
  if (bootWifiConnected)
    startInternetTime(); // otherwise the worker starts it when WiFi comes up
  LOGF("[BOOT] WiFi %s at %lu ms\n",
       WiFi.status() == WL_CONNECTED ? "connected" : "NOT connected",
       (unsigned long)millis());

  if (WiFi.status() == WL_CONNECTED) {
    String ipStr = WiFi.localIP().toString();
    renderBootScreen("WIFI CONNECTED", ipStr.c_str());
  } else {
    renderBootScreen("WIFI SYNCING...", "NVS LOGS ACTIVE");
  }
  delay(800);

  syncQueue = xQueueCreate(15, sizeof(SyncMessage));

  void supabaseBackgroundWorker(void *parameter);
  xTaskCreatePinnedToCore(supabaseBackgroundWorker, "SupabaseWorker", 10240,
                          NULL, 1, NULL, 0);

  queueStateSync();
  updateOutputs();

  lastActivityMillis = millis();
  currentDisplayMode = MODE_CLOCK;
  lastDrawnSecond = -1;
  renderClockDisplay();
}

void handleRotaryEncoder();
void handleMainButton();
void handleResetButton();
void handleModeButton();
void handleTimeouts();
void handleAlarmBuzzer();

void loop() {
  updateBuzzerSequencer();
  handleRotaryEncoder();
  handleMainButton();
  handleResetButton();
  handleModeButton();
  handleTimeouts();
  handleAlarmBuzzer();
  serviceBleTime(); // iPhone Bluetooth time when there is no WiFi time

  if (needResync) {
    needResync = false;
    queueStateSync();
  }

  serviceWatchFace(); // saves the chosen watch face after you stop turning

  // Defer Flash storage & Cloud sync until 600ms after you stop spinning the
  // dial
  if (dialDirty && (millis() - lastDialTurnTime >= 600)) {
    dialDirty = false;
    saveCheckpoint();
    queueStateSync();
  }

  // Active LED Refresh (alarm strobe, hourly colour burst, paused breathing)
  if (isAlarming || isHourlyChimeActive || sessionIsPaused()) {
    updateOutputs();
  }

  // 1-Second Countdown Engine
  if (isRunning && !isAlarming) {
    uint32_t currentMillis = millis();

    if (currentMillis - lastTick > 10000UL) {
      lastTick = currentMillis - 1000UL;
    }

    bool displayNeedsUpdate = false;
    while (currentMillis - lastTick >= 1000UL) {
      lastTick += 1000UL;

      uint32_t &activeRem =
          activeTimerIsSpecial ? specialRemainingSeconds : remainingSeconds;
      uint32_t activeTot =
          activeTimerIsSpecial ? specialTotalSeconds : totalPhaseSeconds;

      if (activeRem > 0) {
        activeRem--;
        displayNeedsUpdate = true;

        if (activeRem > 0) {
          if (activeRem % 60 == 0) {
            saveCheckpoint();
          }
          if (activeRem % CLOUD_HEARTBEAT_SECS == 0) {
            queueStateSync();
          }
        }

        // Timer hit 00:00 -> Alarm triggers with absolute priority
        if (activeRem == 0) {
          isRunning = false;
          isConfirmingReset = false;
          resetBreakHoldActive = false;

          // Preempt and terminate hourly chime instantly
          isHourlyChimeActive = false;
          toneSeqActive = false;
          stopBuzzer();

          isAlarming = true;
          isAlarmSilenced = false;
          alarmStartMillis = millis();
          wakeDisplay();
          currentDisplayMode =
              activeTimerIsSpecial ? MODE_SPECIAL : MODE_POMODORO;
          updateOutputs();
          displayNeedsUpdate = true;

          // Save "finished" (rem = 0) now: if power is lost before Yellow,
          // boot moves on instead of replaying the last minute and logging
          // the same session twice (see loadCheckpoint).
          saveCheckpoint();

          if (activeTimerIsSpecial) {
            queueSessionLog("SPECIAL", specialMinutes);
            recordFocusSession(specialMinutes); // Focus Day face stats
          } else {
            queueSessionLog(getPhaseName(currentState), activeTot / 60);
            if (currentState == STATE_WORK)
              recordFocusSession(activeTot / 60);
          }
          queueStateSync();
          break;
        }
      }
    }

    if (displayNeedsUpdate && !isConfirmingReset &&
        (currentDisplayMode == MODE_POMODORO ||
         currentDisplayMode == MODE_SPECIAL)) {
      updateOledDisplay();
    }
  }

  // Check NTP Time & Top-of-Hour Reminder Trigger
  struct tm timeinfo;
  if (getClock(&timeinfo)) {
    static bool loggedFirstSync = false;
    if (!loggedFirstSync) {
      loggedFirstSync = true;
      LOGF("[BOOT] Clock synced at %lu ms\n", (unsigned long)millis());
    }
    // Detect top of the hour (e.g., 01:00:00, 02:00:00)
    if (timeinfo.tm_min == 0 && timeinfo.tm_sec == 0) {
      if (lastChimedHour != timeinfo.tm_hour) {
        lastChimedHour = timeinfo.tm_hour;
        // Strict priority: Only trigger chime if no timer alarm is ringing
        if (!isAlarming) {
          triggerHourlyReminder();
        }
      }
    }

    // Refresh Live Clock display once per second
    if (currentDisplayMode == MODE_CLOCK) {
      if (timeinfo.tm_sec != lastDrawnSecond) {
        lastDrawnSecond = timeinfo.tm_sec;
        renderClockDisplay();
      }
    } else {
      // Timer screens show the clock in their top bar: redraw when the
      // minute changes (a running timer already redraws every second)
      static int lastTopBarMinute = -1;
      if (timeinfo.tm_min != lastTopBarMinute) {
        lastTopBarMinute = timeinfo.tm_min;
        updateOledDisplay();
      }
    }
  } else {
    if (currentDisplayMode == MODE_CLOCK &&
        (millis() - lastClockSyncRetry > 1000)) {
      lastClockSyncRetry = millis();
      renderClockDisplay();
    }
  }

  delay(LOOP_DELAY_MS);
}

void handleRotaryEncoder() {
  int16_t steps = 0;
  noInterrupts();
  steps = encoderDelta;
  encoderDelta = 0;
  interrupts();

  if (steps == 0)
    return;
  wakeDisplay();

  if (isAlarming || isConfirmingReset)
    return;

  // On the clock screen the knob switches watch faces
  if (currentDisplayMode == MODE_CLOCK) {
    changeWatchFace(steps);
    playButtonClickBeep();
    lastDrawnSecond = -1;
    renderClockDisplay();
    return;
  }

  if (currentDisplayMode == MODE_SPECIAL && isSpecialSetting) {
    int newMins = (int)specialMinutes + (steps * 5);
    while (newMins > 60) // wrap around the 5..60 range (12 steps of 5)
      newMins -= 60;
    while (newMins < 5)
      newMins += 60;

    specialMinutes = (uint8_t)newMins;
    specialTotalSeconds = (uint32_t)specialMinutes * 60;
    specialRemainingSeconds = specialTotalSeconds;

    dialDirty = true;
    lastDialTurnTime = millis();

    if (steps > 0)
      playButtonClickBeep();
    else
      playBreakDecreaseBeep();

    updateOledDisplay();
    return;
  }

  if (currentDisplayMode == MODE_POMODORO && !activeTimerIsSpecial) {
    if (currentState == STATE_SHORT_BREAK || currentState == STATE_LONG_BREAK) {
      adjustBreakTimeFast(steps * 5);
    } else {
      adjustWorkTime(steps * WORK_STEP_MINUTES);
    }
  }
}

// Knob on the WORK screen (25-90 min, 5-min steps, stops at the limits).
//  - Fresh session (paused, not started): changes the saved default work
//    length, so future work sessions use it too.
//  - Mid-session (running, or paused part-way): changes only this session;
//    remaining time never drops below 1 minute.
void adjustWorkTime(int deltaMinutes) {
  if (activeTimerIsSpecial || currentState != STATE_WORK || deltaMinutes == 0)
    return;

  const int32_t minTot = WORK_MIN_MINUTES * 60L;
  const int32_t maxTot = WORK_MAX_MINUTES * 60L;
  int32_t delta = (int32_t)deltaMinutes * 60L;
  int32_t newTot = (int32_t)totalPhaseSeconds + delta;
  if (newTot < minTot)
    newTot = minTot;
  if (newTot > maxTot)
    newTot = maxTot;
  delta = newTot - (int32_t)totalPhaseSeconds;
  if (delta == 0)
    return; // already at a limit

  bool freshSession = !isRunning && remainingSeconds == totalPhaseSeconds;

  if (freshSession) {
    workMinutes = (uint8_t)(newTot / 60);
    totalPhaseSeconds = (uint32_t)newTot;
    remainingSeconds = (uint32_t)newTot;
  } else {
    int32_t newRem = (int32_t)remainingSeconds + delta;
    if (newRem < 60)
      return; // would leave less than a minute; ignore this click
    totalPhaseSeconds = (uint32_t)newTot;
    remainingSeconds = (uint32_t)newRem;
  }

  if (delta > 0)
    playButtonClickBeep();
  else
    playBreakDecreaseBeep();

  dialDirty = true; // saves to flash + syncs to cloud 600ms after last turn
  lastDialTurnTime = millis();
  updateOledDisplay();
}

void adjustBreakTimeFast(int deltaMinutes) {
  if (activeTimerIsSpecial)
    return;
  if (currentState != STATE_SHORT_BREAK && currentState != STATE_LONG_BREAK)
    return;

  // A fast multi-step turn stops at the limit instead of being ignored.
  // Totals stay on 5-minute steps (loadCheckpoint expects that).
  if (deltaMinutes > 0) {
    uint32_t addSecs = (uint32_t)deltaMinutes * 60UL;
    uint32_t room = (totalPhaseSeconds < BREAK_MAX_CAP_SECS)
                        ? BREAK_MAX_CAP_SECS - totalPhaseSeconds
                        : 0;
    if (addSecs > room)
      addSecs = room;
    if (addSecs > 0) {
      remainingSeconds += addSecs;
      totalPhaseSeconds += addSecs;
      playButtonClickBeep();
      dialDirty = true;
      lastDialTurnTime = millis();
      updateOledDisplay();
    }
  } else if (deltaMinutes < 0) {
    uint32_t subSecs = (uint32_t)(-deltaMinutes) * 60UL;
    uint32_t room = (totalPhaseSeconds > BREAK_MIN_FLOOR_SECS)
                        ? totalPhaseSeconds - BREAK_MIN_FLOOR_SECS
                        : 0;
    if (subSecs > room)
      subSecs = room;
    while (subSecs > 0 && remainingSeconds <= subSecs) // keep time left > 0
      subSecs -= 300;
    if (subSecs > 0) {
      remainingSeconds -= subSecs;
      totalPhaseSeconds -= subSecs;
      playBreakDecreaseBeep();
      dialDirty = true;
      lastDialTurnTime = millis();
      updateOledDisplay();
    }
  }
}

void handleTimeouts() {
  uint32_t now = millis();

  if (isConfirmingReset &&
      (now - resetPromptStartMillis >= RESET_PROMPT_TIMEOUT_MS)) {
    isConfirmingReset = false;
    playButtonClickBeep();
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
  }

  if (isAlarming && !isAlarmSilenced &&
      (now - alarmStartMillis >= ALARM_SILENCE_TIMEOUT_MS)) {
    isAlarmSilenced = true;
    stopBuzzer();
  }

  if (!isDisplayDimmed && (!isAlarming || isAlarmSilenced) &&
      !isConfirmingReset && oledFound) {
    if (now - lastActivityMillis >= OLED_DIM_TIMEOUT_MS) {
      display.setContrast(CONTRAST_DIM);
      isDisplayDimmed = true;
    }
  }
}

bool wasPressed(uint8_t idx) {
  Button &b = buttons[idx];
  int reading = digitalRead(b.pin);
  bool pressed = false;

  if (reading != b.lastReading) {
    b.lastChange = millis();
  }
  if ((millis() - b.lastChange) > debounceDelay && reading != b.state) {
    b.state = reading;
    if (b.state == LOW) {
      pressed = true;
      wakeDisplay();
    }
  }
  b.lastReading = reading;
  return pressed;
}

void advanceState();

// Black Button: Mode Switch
void handleModeButton() {
  if (!wasPressed(BTN_MODE) || isAlarming)
    return;

  if (isConfirmingReset) {
    isConfirmingReset = false;
  }

  resetBreakHoldActive = false;
  playButtonClickBeep();

  if (isRunning) {
    if (currentDisplayMode == MODE_CLOCK) {
      currentDisplayMode = activeTimerIsSpecial ? MODE_SPECIAL : MODE_POMODORO;
      updateOutputs();
      updateOledDisplay();
    } else {
      currentDisplayMode = MODE_CLOCK;
      lastDrawnSecond = -1;
      updateOutputs();
      renderClockDisplay();
    }
    return;
  }

  bool specialPausedMidRun = (specialRemainingSeconds < specialTotalSeconds &&
                              specialRemainingSeconds > 0);

  if (currentDisplayMode == MODE_CLOCK) {
    if (specialPausedMidRun) {
      activeTimerIsSpecial = true;
      isSpecialSetting = false;
      currentDisplayMode = MODE_SPECIAL;
    } else {
      activeTimerIsSpecial = false;
      isSpecialSetting = false;
      currentDisplayMode = MODE_POMODORO;
    }
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
  } else if (currentDisplayMode == MODE_POMODORO) {
    if (specialPausedMidRun) {
      currentDisplayMode = MODE_CLOCK;
      lastDrawnSecond = -1;
      updateOutputs();
      renderClockDisplay();
    } else {
      activeTimerIsSpecial = true;
      isSpecialSetting = true;
      specialTotalSeconds = (uint32_t)specialMinutes * 60;
      specialRemainingSeconds = specialTotalSeconds;
      currentDisplayMode = MODE_SPECIAL;
      updateOutputs();
      updateOledDisplay();
      queueStateSync();
    }
  } else if (currentDisplayMode == MODE_SPECIAL) {
    if (specialPausedMidRun) {
      activeTimerIsSpecial = false;
      isSpecialSetting = false;
      currentDisplayMode = MODE_POMODORO;
      updateOutputs();
      updateOledDisplay();
      queueStateSync();
    } else {
      isSpecialSetting = false;
      activeTimerIsSpecial = false;
      currentDisplayMode = MODE_CLOCK;
      lastDrawnSecond = -1;
      updateOutputs();
      renderClockDisplay();
    }
  }
}

// Yellow Button: Start/Pause & Direct Pomodoro Entry from Clock
void handleMainButton() {
  if (!wasPressed(BTN_START))
    return;

  resetBreakHoldActive = false;

  // From Clock while a timer is RUNNING: just show that timer (never switch
  // which timer is counting down)
  if (currentDisplayMode == MODE_CLOCK && isRunning) {
    playButtonClickBeep();
    currentDisplayMode = activeTimerIsSpecial ? MODE_SPECIAL : MODE_POMODORO;
    updateOutputs();
    updateOledDisplay();
    return;
  }

  // From Clock (idle/paused): Jump directly to Pomodoro Timer
  if (currentDisplayMode == MODE_CLOCK) {
    playButtonClickBeep();
    activeTimerIsSpecial = false;
    isSpecialSetting = false;
    currentDisplayMode = MODE_POMODORO;
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
    return;
  }

  // From Special Set: Start Countdown
  if (currentDisplayMode == MODE_SPECIAL && isSpecialSetting) {
    playButtonClickBeep();
    isSpecialSetting = false;
    activeTimerIsSpecial = true;
    specialTotalSeconds = (uint32_t)specialMinutes * 60;
    specialRemainingSeconds = specialTotalSeconds;
    isRunning = true;
    lastTick = millis();
    saveCheckpoint();
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
    return;
  }

  if (isConfirmingReset) {
    isConfirmingReset = false;
    playButtonClickBeep();
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
  } else if (isAlarming) {
    isAlarming = false;
    isAlarmSilenced = false;
    stopBuzzer();
    playButtonClickBeep();
    advanceState();
  } else {
    playButtonClickBeep();
    isRunning = !isRunning;
    if (isRunning) {
      lastTick = millis();
    } else {
      saveCheckpoint();
    }
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
  }
}

void skipBreakToWork();
void executeReset();

// Rotary Knob Click: Reset/Cancel & Direct Special Entry from Clock
void handleResetButton() {
  if (!wasPressed(BTN_RESET) || isAlarming)
    return;

  // 1a. From Clock while a timer is RUNNING: just show that timer (never
  // abandon a running Pomodoro by starting Special)
  if (currentDisplayMode == MODE_CLOCK && isRunning) {
    playButtonClickBeep();
    currentDisplayMode = activeTimerIsSpecial ? MODE_SPECIAL : MODE_POMODORO;
    updateOutputs();
    updateOledDisplay();
    return;
  }

  // 1b. From Clock (idle/paused): Jump directly to Special Timer
  if (currentDisplayMode == MODE_CLOCK) {
    playButtonClickBeep();
    activeTimerIsSpecial = true;
    bool specialPausedMidRun = (specialRemainingSeconds < specialTotalSeconds &&
                                specialRemainingSeconds > 0);
    if (!isRunning && !specialPausedMidRun) {
      isSpecialSetting = true;
      specialTotalSeconds = (uint32_t)specialMinutes * 60;
      specialRemainingSeconds = specialTotalSeconds;
    }
    currentDisplayMode = MODE_SPECIAL;
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
    return;
  }

  // 2. From Special Setting Screen: Clicking the knob STARTS the timer
  if (currentDisplayMode == MODE_SPECIAL && isSpecialSetting) {
    playButtonClickBeep();
    isSpecialSetting = false;
    activeTimerIsSpecial = true;
    specialTotalSeconds = (uint32_t)specialMinutes * 60;
    specialRemainingSeconds = specialTotalSeconds;
    isRunning = true;
    lastTick = millis();
    saveCheckpoint();
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
    return;
  }

  // 3. Normal Reset Confirmation while a timer is active
  if (!isConfirmingReset) {
    isConfirmingReset = true;
    resetPromptStartMillis = millis();
    stopBuzzer();
    playResetPromptBeepBeep();
    updateOledDisplay();
    queueStateSync();
  } else {
    if (!activeTimerIsSpecial && (currentState == STATE_SHORT_BREAK ||
                                  currentState == STATE_LONG_BREAK)) {
      skipBreakToWork();
    } else {
      executeReset();
    }
  }
}

void executeReset() {
  isConfirmingReset = false;
  isAlarming = false;
  isAlarmSilenced = false;
  stopBuzzer();
  playResetConfirmedBeep();

  if (activeTimerIsSpecial) {
    isRunning = false;
    isSpecialSetting = true;
    specialTotalSeconds = (uint32_t)specialMinutes * 60;
    specialRemainingSeconds = specialTotalSeconds;
  } else {
    totalPhaseSeconds = getDurationForState(currentState);
    remainingSeconds = totalPhaseSeconds;
    isRunning = false;
  }

  saveCheckpoint();
  updateOutputs();
  updateOledDisplay();
  queueStateSync();
}

void skipBreakToWork() {
  isConfirmingReset = false;
  isAlarming = false;
  isAlarmSilenced = false;
  stopBuzzer();
  playResetConfirmedBeep();

  if (currentState == STATE_LONG_BREAK || pomodoroCount >= 4) {
    pomodoroCount = 0;
  }

  currentState = STATE_WORK;
  totalPhaseSeconds = DURATION_WORK;
  remainingSeconds = DURATION_WORK;
  isRunning = false;
  lastTick = millis();

  saveCheckpoint();
  updateOutputs();
  updateOledDisplay();
  queueStateSync();
}

// --- Alarm tunes: {frequency Hz (0 = rest), length ms} ---
// Work done -> rising "time for a break"
static const uint16_t TUNE_WORK_DONE[][2] = {
    {1047, 110}, {1319, 110}, {1568, 110}, {2093, 260}};
// Break over -> "back to work" call
static const uint16_t TUNE_BREAK_OVER[][2] = {
    {1568, 120}, {0, 60}, {1568, 120}, {0, 60}, {2093, 300}};
// Special done -> sparkly run
static const uint16_t TUNE_SPECIAL_DONE[][2] = {
    {2093, 90}, {2637, 90}, {3136, 90}, {0, 70}, {2637, 90}, {3136, 260}};

// Timer alarm with absolute audio priority.
// Plays the tune for the phase that just ended, repeating with an
// escalation: 0-20 s soft every 3 s, 20-45 s medium every 1.5 s,
// then full volume every 0.6 s until the 90 s auto-silence.
void handleAlarmBuzzer() {
  static bool playing = false; // currently inside one play of the tune
  static bool firstPlay = true;
  static uint8_t noteIdx = 0;
  static uint32_t noteStart = 0, tuneEnd = 0, seenAlarmStart = 0;

  // If the alarm is firing, preempt and kill any ongoing hourly chime tones
  if (isAlarming && !isAlarmSilenced) {
    if (isHourlyChimeActive || toneSeqActive) {
      isHourlyChimeActive = false;
      toneSeqActive = false;
      stopBuzzer();
    }
  }

  if (!isAlarming || isAlarmSilenced || isConfirmingReset) {
    if (playing) { // only stop our own sound, never a button click
      if (!toneSeqActive)
        stopBuzzer();
      playing = false;
    }
    return;
  }

  if (alarmStartMillis != seenAlarmStart) { // a new alarm: play right away
    seenAlarmStart = alarmStartMillis;
    playing = false;
    firstPlay = true;
  }

  const uint16_t(*tune)[2];
  uint8_t len;
  if (activeTimerIsSpecial) {
    tune = TUNE_SPECIAL_DONE;
    len = sizeof(TUNE_SPECIAL_DONE) / sizeof(TUNE_SPECIAL_DONE[0]);
  } else if (currentState == STATE_WORK) {
    tune = TUNE_WORK_DONE;
    len = sizeof(TUNE_WORK_DONE) / sizeof(TUNE_WORK_DONE[0]);
  } else {
    tune = TUNE_BREAK_OVER;
    len = sizeof(TUNE_BREAK_OVER) / sizeof(TUNE_BREAK_OVER[0]);
  }

  uint32_t now = millis();
  uint32_t elapsed = now - alarmStartMillis;
  uint8_t duty;
  uint32_t gap;
  if (elapsed < 20000UL) {
    duty = ALARM_DUTY_SOFT;
    gap = 3000;
  } else if (elapsed < 45000UL) {
    duty = ALARM_DUTY_MED;
    gap = 1500;
  } else {
    duty = BUZZER_ALARM_DUTY;
    gap = 600;
  }

  if (!playing) {
    if (firstPlay || now - tuneEnd >= gap) {
      firstPlay = false;
      playing = true;
      noteIdx = 0;
      noteStart = now;
      setBuzzerTone(tune[0][0], duty); // freq 0 -> stopBuzzer()
    }
    return;
  }

  if (now - noteStart >= tune[noteIdx][1]) {
    noteIdx++;
    if (noteIdx >= len) {
      stopBuzzer();
      playing = false;
      tuneEnd = now;
    } else {
      noteStart = now;
      setBuzzerTone(tune[noteIdx][0], duty);
    }
  }
}

void advanceState() {
  if (activeTimerIsSpecial) {
    isRunning = false;
    isSpecialSetting = true;
    specialTotalSeconds = (uint32_t)specialMinutes * 60;
    specialRemainingSeconds = specialTotalSeconds;
    currentDisplayMode = MODE_SPECIAL;

    saveCheckpoint();
    updateOutputs();
    updateOledDisplay();
    queueStateSync();
    return;
  }

  if (currentState == STATE_WORK) {
    pomodoroCount++;
    if (pomodoroCount >= 4) {
      currentState = STATE_LONG_BREAK;
      totalPhaseSeconds = DURATION_LONG_BREAK;
    } else {
      currentState = STATE_SHORT_BREAK;
      totalPhaseSeconds = DURATION_SHORT_BREAK;
    }
  } else {
    if (currentState == STATE_LONG_BREAK || pomodoroCount >= 4) {
      pomodoroCount = 0;
    }
    currentState = STATE_WORK;
    totalPhaseSeconds = DURATION_WORK;
  }

  remainingSeconds = totalPhaseSeconds;
  isRunning = true;
  lastTick = millis();

  saveCheckpoint();
  updateOutputs();
  updateOledDisplay();
  queueStateSync();
}

void drawProgressLine(int xStart, int y, int maxWidth, float progress) {
  if (progress < 0.0f)
    progress = 0.0f;
  if (progress > 1.0f)
    progress = 1.0f;

  int solidWidth = (int)(progress * maxWidth);
  if (solidWidth > 0) {
    display.fillRect(xStart, y, solidWidth, 2, SH110X_WHITE);
  }
  for (int x = xStart + solidWidth + 3; x <= xStart + maxWidth; x += 4) {
    display.drawPixel(x, y, SH110X_WHITE);
  }
}

extern volatile bool bleTimeActive; // ble_time.ino

void renderClockDisplay() {
  if (!oledFound)
    return;

  struct tm timeinfo;
  if (!getClock(&timeinfo)) {
    renderBootScreen("SYNCING CLOCK...",
                     bleTimeActive ? "WIFI OR IPHONE BT" : "BD STANDARD TIME");
    return;
  }

  display.clearDisplay();
  drawWatchFace(timeinfo); // selected face (watchfaces.ino)
  applyBurnInShift();      // 1px drift every 2 min to prevent OLED burn-in
  safeDisplayFlush();
}

// Timer screens (WORK / BREAK / SPECIAL) are drawn in timer_screens.ino
void updateOledDisplay() {
  if (!oledFound || currentDisplayMode == MODE_CLOCK)
    return;
  struct tm t;
  bool hasClock = getClock(&t);
  display.clearDisplay();
  if (currentDisplayMode == MODE_SPECIAL)
    renderSpecialScreen(hasClock ? &t : nullptr);
  else
    renderPomodoroScreen(hasClock ? &t : nullptr);
  safeDisplayFlush();
}

void queueStateSync() {
  if (!syncQueue)
    return;

  SyncMessage msg;
  memset(&msg, 0, sizeof(msg));
  msg.action = ACTION_UPDATE_STATE;

  if (activeTimerIsSpecial) {
    strncpy(msg.phase, "SPECIAL", sizeof(msg.phase) - 1);
    msg.running = (isAlarming || isSpecialSetting) ? false : isRunning;
    msg.remaining = specialRemainingSeconds;
    msg.total = specialTotalSeconds;
  } else {
    strncpy(msg.phase, getPhaseName(currentState), sizeof(msg.phase) - 1);
    msg.running = isAlarming ? false : isRunning;
    msg.remaining = remainingSeconds;
    msg.total = totalPhaseSeconds;
  }

  msg.count = pomodoroCount;
  xQueueSend(syncQueue, &msg, 0);
}

void queueSessionLog(const char *phaseName, uint32_t mins) {
  SyncMessage msg;
  memset(&msg, 0, sizeof(msg));
  msg.action = ACTION_LOG_SESSION;
  strncpy(msg.phase, phaseName, sizeof(msg.phase) - 1);
  msg.durationMins = mins;
  getUtcIsoTimestamp(msg.completedAt, sizeof(msg.completedAt));

  persistLogToFlash(msg);

  if (syncQueue) {
    xQueueSend(syncQueue, &msg, 0);
  }
}

static int sendToSupabase(const char *path, const char *payload,
                          const char *authHeader, bool isPost) {
  if (ESP.getFreeHeap() < 35000) {
    secureClient.stop();
  }

  char url[160];
  snprintf(url, sizeof(url), "%s%s", SUPABASE_URL, path);

  int code = -1;
  for (int attempt = 0; attempt < 2; attempt++) {
    vTaskDelay(pdMS_TO_TICKS(10));

    httpClient.begin(secureClient, url);
    httpClient.addHeader("apikey", SUPABASE_KEY);
    httpClient.addHeader("Authorization", authHeader);
    httpClient.addHeader("Content-Type", "application/json");

    size_t len = strlen(payload);
    code = isPost ? httpClient.POST((uint8_t *)payload, len)
                  : httpClient.PATCH((uint8_t *)payload, len);
    httpClient.end();

    if (code > 0)
      break;
    secureClient.stop();
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return code;
}

static bool sendState(const SyncMessage &m, const char *authHeader) {
  char payload[200];
  snprintf(payload, sizeof(payload),
           "{\"phase\":\"%s\",\"is_running\":%s,\"remaining_seconds\":%u,"
           "\"total_phase_seconds\":%u,\"pomodoro_count\":%u}",
           m.phase, m.running ? "true" : "false", (unsigned)m.remaining,
           (unsigned)m.total, (unsigned)m.count);
  int code = sendToSupabase("/rest/v1/device_state?id=eq.1", payload,
                            authHeader, false);
  LOGF("[SUPABASE] State sync HTTP %d\n", code);
  return code >= 200 && code < 300;
}

static bool sendLog(const SyncMessage &m, const char *authHeader) {
  char payload[160];
  if (m.completedAt[0] != '\0') {
    snprintf(
        payload, sizeof(payload),
        "{\"phase\":\"%s\",\"duration_minutes\":%u,\"completed_at\":\"%s\"}",
        m.phase, (unsigned)m.durationMins, m.completedAt);
  } else {
    snprintf(payload, sizeof(payload),
             "{\"phase\":\"%s\",\"duration_minutes\":%u}", m.phase,
             (unsigned)m.durationMins);
  }
  int code = sendToSupabase("/rest/v1/session_logs", payload, authHeader, true);
  LOGF("[SUPABASE] Session log HTTP %d\n", code);
  return code >= 200 && code < 300;
}

void supabaseBackgroundWorker(void *parameter) {
  static char authHeader[260];
  snprintf(authHeader, sizeof(authHeader), "Bearer %s", SUPABASE_KEY);

  SyncMessage msg, nextMsg;
  uint32_t lastReconnect = 0;
  uint32_t reconnectBackoff = RECONNECT_BACKOFF_MIN;
  bool wasConnected = (WiFi.status() == WL_CONNECTED);

  secureClient.setInsecure();
  httpClient.setReuse(true);
  httpClient.setConnectTimeout(5000);
  httpClient.setTimeout(5000);

  for (;;) {
    bool wifiOnline = (WiFi.status() == WL_CONNECTED);
    uint8_t pendingFlashLogs = pendingLogCount();

    // Offline: check every 2s so we notice WiFi coming back quickly (to sync
    // the clock & state). Online: wake for pending logs or a 30s idle tick.
    TickType_t wait = !wifiOnline              ? pdMS_TO_TICKS(2000)
                      : (pendingFlashLogs > 0) ? pdMS_TO_TICKS(15000)
                                               : pdMS_TO_TICKS(30000);
    bool got = (xQueueReceive(syncQueue, &msg, wait) == pdTRUE);

    if (got) {
      while (msg.action == ACTION_UPDATE_STATE &&
             uxQueueMessagesWaiting(syncQueue) > 0) {
        if (xQueuePeek(syncQueue, &nextMsg, 0) == pdTRUE &&
            nextMsg.action == ACTION_UPDATE_STATE) {
          xQueueReceive(syncQueue, &msg, 0);
        } else {
          break;
        }
      }
    }

    if (WiFi.status() != WL_CONNECTED) {
      wasConnected = false;
      // Router missing: stop the driver's non-stop retry scanning (it keeps
      // the radio busy and the board warm). We retry ourselves with backoff
      // instead: 20 s, 40 s, then every 60 s - each try is a short scan.
      if (millis() > 30000UL && WiFi.getAutoReconnect())
        WiFi.setAutoReconnect(false); // not during boot: slow routers need it
      if (millis() - lastReconnect >= reconnectBackoff) {
        lastReconnect = millis();
        WiFi.reconnect();
        reconnectBackoff = (reconnectBackoff * 2 > RECONNECT_BACKOFF_MAX)
                               ? RECONNECT_BACKOFF_MAX
                               : (reconnectBackoff * 2);
      }
      continue;
    }

    reconnectBackoff = RECONNECT_BACKOFF_MIN;
    if (!wasConnected) {
      wasConnected = true;
      WiFi.setAutoReconnect(true); // online again: quick recovery from blips
      needResync = true;
      // First time online, or clock still not set: (re)start NTP now, so the
      // request goes out immediately instead of on SNTP's 15s+ retry timer.
      if (!ntpStarted || time(nullptr) < 1700000000L) {
        startInternetTime();
        LOGF("[NTP] WiFi up: started NTP at %lu ms\n", (unsigned long)millis());
      }
    }

    SyncMessage flashLog;
    while (popLogFromFlash(&flashLog)) {
      if (sendLog(flashLog, authHeader)) {
        removeOldestLogFromFlash(flashLog);
      } else {
        break;
      }
    }

    if (got && msg.action == ACTION_UPDATE_STATE) {
      sendState(msg, authHeader);
    }
  }
}