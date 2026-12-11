// ======================================================
// WATCH FACES  -  shown on the CLOCK screen
// Turn the knob while the clock is showing to switch faces.
// The chosen face is saved to flash and survives power cuts.
//
//   1 BIG        extra-large time (default)
//   2 FOCUS DAY  today's sessions vs goal, focus time, streak
//   3 ANALOG     round clock with hands + digital time (no seconds)
// ======================================================

#define FACE_COUNT 3
static const char *const FACE_NAMES[FACE_COUNT] = {"BIG", "FOCUS DAY",
                                                   "ANALOG"};

// --- Face settings ---
#define DAILY_SESSION_GOAL 8 // Focus Day: target sessions per day
#define LOCAL_UTC_OFFSET_SECS (6L * 3600L) // Bangladesh (UTC+6, no DST)

#define FACE_LABEL_MS 1500UL      // face name popup after switching
#define FACE_SAVE_DELAY_MS 2000UL // save to flash after you stop turning
#define BURN_IN_SHIFT_MS 120000UL // nudge the image 1px every 2 minutes

#define W SH110X_WHITE
#define B SH110X_BLACK

uint8_t currentFace = 0;
uint32_t faceLabelUntil = 0;
bool faceDirty = false;
uint32_t faceChangedAt = 0;

// Daily focus stats (counted on the device; reset at local midnight)
uint32_t statsDay = 0;
uint16_t todaySessions = 0;
uint16_t todayFocusMin = 0;
uint32_t lastActiveDay = 0;
uint16_t streakDays = 0;

static const char *const DAY_SHORT[7] = {"SUN", "MON", "TUE", "WED",
                                         "THU", "FRI", "SAT"};
static const char *const MONTH_SHORT[12] = {"JAN", "FEB", "MAR", "APR",
                                            "MAY", "JUN", "JUL", "AUG",
                                            "SEP", "OCT", "NOV", "DEC"};

// ------------------------------------------------------
// Helpers
// ------------------------------------------------------
int to12h(int h) {
  int x = h % 12;
  return x == 0 ? 12 : x;
}

const char *amPm(int h) { return h >= 12 ? "PM" : "AM"; }

// Right-align text so it ends at pixel column rightX
void printRight(const char *s, int rightX, int y, uint8_t size) {
  int width = (int)strlen(s) * 6 * size - size;
  display.setTextSize(size);
  display.setCursor(rightX - width, y);
  display.print(s);
}

// "1h05m" or "45m"
void formatDuration(char *buf, size_t len, uint32_t mins) {
  if (mins >= 60) {
    snprintf(buf, len, "%luh%02lum", (unsigned long)(mins / 60),
             (unsigned long)(mins % 60));
  } else {
    snprintf(buf, len, "%lum", (unsigned long)mins);
  }
}

// Small header used by several faces: "10:42 PM" left, "WED 09" right
void drawSmallHeader(const struct tm &t) {
  char buf[16];
  display.setTextSize(1);
  snprintf(buf, sizeof(buf), "%d:%02d %s", to12h(t.tm_hour), t.tm_min,
           amPm(t.tm_hour));
  display.setCursor(3, 1);
  display.print(buf);
  snprintf(buf, sizeof(buf), "%s %02d", DAY_SHORT[t.tm_wday], t.tm_mday);
  printRight(buf, 125, 1, 1);
  display.drawFastHLine(3, 10, 123, W);
}

// Days since 1970 in local time (0 if the clock is not synced yet)
uint32_t localDayNumber() {
  time_t now = time(nullptr);
  if (now < 1700000000L)
    return 0;
  return (uint32_t)((now + LOCAL_UTC_OFFSET_SECS) / 86400L);
}

// ------------------------------------------------------
// Settings, stats & face switching (called from the main sketch)
// ------------------------------------------------------
void loadWatchFacePrefs() {
  // "face2": new key for the 3-face layout, so it starts on BIG (face 0)
  currentFace = prefs.getUChar("face2", 0);
  if (currentFace >= FACE_COUNT)
    currentFace = 0;
  statsDay = prefs.getUInt("st_day", 0);
  todaySessions = prefs.getUShort("st_ses", 0);
  todayFocusMin = prefs.getUShort("st_min", 0);
  lastActiveDay = prefs.getUInt("st_last", 0);
  streakDays = prefs.getUShort("st_strk", 0);
}

// Clear today's counters when the date changes (RAM only)
void rollStatsDay() {
  uint32_t today = localDayNumber();
  if (today && statsDay != today) {
    statsDay = today;
    todaySessions = 0;
    todayFocusMin = 0;
  }
}

// Called when a WORK or SPECIAL session finishes
void recordFocusSession(uint32_t mins) {
  uint32_t today = localDayNumber();
  if (!today)
    return; // clock not synced; can't tell which day it is
  rollStatsDay();
  todaySessions++;
  todayFocusMin += (uint16_t)mins;
  if (lastActiveDay != today) {
    streakDays = (lastActiveDay + 1 == today) ? streakDays + 1 : 1;
    lastActiveDay = today;
  }
  prefs.putUInt("st_day", statsDay);
  prefs.putUShort("st_ses", todaySessions);
  prefs.putUShort("st_min", todayFocusMin);
  prefs.putUInt("st_last", lastActiveDay);
  prefs.putUShort("st_strk", streakDays);
}

// A streak survives until the end of the day after your last session
uint16_t currentStreak() {
  uint32_t today = localDayNumber();
  if (!today || !lastActiveDay)
    return 0;
  if (lastActiveDay == today || lastActiveDay + 1 == today)
    return streakDays;
  return 0;
}

void changeWatchFace(int steps) {
  int f = ((int)currentFace + steps) % FACE_COUNT;
  if (f < 0)
    f += FACE_COUNT;
  currentFace = (uint8_t)f;
  faceLabelUntil = millis() + FACE_LABEL_MS;
  faceDirty = true;
  faceChangedAt = millis();
}

// Call from loop(): saves the face choice once you stop turning
void serviceWatchFace() {
  if (faceDirty && millis() - faceChangedAt >= FACE_SAVE_DELAY_MS) {
    faceDirty = false;
    prefs.putUChar("face2", currentFace);
  }
}

// OLED burn-in protection: shift the finished frame by up to 1px right/down,
// cycling every 2 minutes. Works directly on the 128x64 frame buffer
// (8 pages of 128 bytes, 1 bit per pixel, LSB = top row of the page).
void applyBurnInShift() {
  static const uint8_t DX[4] = {0, 1, 1, 0};
  static const uint8_t DY[4] = {0, 0, 1, 1};
  uint8_t step = (millis() / BURN_IN_SHIFT_MS) % 4;
  uint8_t dx = DX[step], dy = DY[step];
  if (!dx && !dy)
    return;

  uint8_t *buf = display.getBuffer();
  const int WIDTH = 128, PAGES = 8;
  if (dy) {
    for (int x = 0; x < WIDTH; x++) {
      uint64_t col = 0;
      for (int p = 0; p < PAGES; p++)
        col |= (uint64_t)buf[x + p * WIDTH] << (8 * p);
      col <<= dy;
      for (int p = 0; p < PAGES; p++)
        buf[x + p * WIDTH] = (uint8_t)(col >> (8 * p));
    }
  }
  if (dx) {
    for (int p = 0; p < PAGES; p++) {
      uint8_t *row = buf + p * WIDTH;
      memmove(row + dx, row, WIDTH - dx);
      memset(row, 0, dx);
    }
  }
}

// ------------------------------------------------------
// FACE 1: BIG (default)
//   10:42 PM   <- digits 24x32px, "PM" + seconds to the right of the minutes
//   ------     <- divider
//   WED 09 DEC <- size-2 date, centred
// ------------------------------------------------------
void faceBig(const struct tm &t) {
  char hh[3], mm[3], ss[3];
  snprintf(hh, sizeof(hh), "%02d", to12h(t.tm_hour));
  snprintf(mm, sizeof(mm), "%02d", t.tm_min);
  snprintf(ss, sizeof(ss), "%02d", t.tm_sec);

  // Digits: size 4 wide x 5 tall -> glyphs 20x35px, rows y=1..35
  display.setTextSize(4, 5);
  display.setCursor(1, 1);
  display.print(hh); // x 1..44
  display.fillRect(48, 10, 4, 4, W); // colon, centered on the digits
  display.fillRect(48, 22, 4, 4, W);
  display.setCursor(55, 1);
  display.print(mm); // x 55..98

  // AM/PM on top, seconds (size 2) bottom-aligned with the digits
  display.setTextSize(1);
  display.setCursor(105, 1);
  display.print(amPm(t.tm_hour));
  display.setTextSize(2);
  display.setCursor(103, 22);
  display.print(ss); // x 103..124, y 22..35

  display.drawFastHLine(1, 39, 125, W);

  // Date: blocky like size 2 but 12px tall (rows y=46..57),
  // spread across the width: day left, date centered, month right.
  char num[4];
  snprintf(num, sizeof(num), "%02d", t.tm_mday);
  const char *day = DAY_SHORT[t.tm_wday], *mon = MONTH_SHORT[t.tm_mon];
  drawDateText(day, 2, 46);
  drawDateText(num, 64 - dateTextWidth(num) / 2, 46);
  drawDateText(mon, 126 - dateTextWidth(mon), 46);
}

// Built-in 5x7 font drawn 2px wide and 12px tall (row heights below),
// a little smaller than setTextSize(2) (14px) with the same blocky look.
static const uint8_t DATE_ROW_H[7] = {2, 1, 2, 2, 1, 2, 2};
#define DATE_CHAR_ADV 12 // 10px glyph + 2px gap, same as size 2

int dateTextWidth(const char *s) {
  int n = strlen(s);
  return n ? n * DATE_CHAR_ADV - 2 : 0;
}

void drawDateText(const char *s, int x, int y) {
  static GFXcanvas1 glyph(6, 8); // one size-1 char, read back pixel by pixel
  for (; *s; s++, x += DATE_CHAR_ADV) {
    glyph.fillScreen(0);
    glyph.drawChar(0, 0, *s, 1, 0, 1);
    int py = y;
    for (int r = 0; r < 7; r++) {
      for (int c = 0; c < 5; c++)
        if (glyph.getPixel(c, r))
          display.fillRect(x + c * 2, py, 2, DATE_ROW_H[r], W);
      py += DATE_ROW_H[r];
    }
  }
}

// ------------------------------------------------------
// FACE 2: FOCUS DAY
// ------------------------------------------------------
void faceFocus(const struct tm &t) {
  char buf[24];
  rollStatsDay();
  drawSmallHeader(t);

  display.setTextSize(1);
  display.setCursor(3, 15);
  display.print("TODAY");
  for (int i = 0; i < DAILY_SESSION_GOAL; i++) {
    int x = 40 + i * 8;
    if (i < todaySessions)
      display.fillCircle(x, 18, 2, W);
    else
      display.drawCircle(x, 18, 2, W);
  }
  snprintf(buf, sizeof(buf), "%u/%u", todaySessions, DAILY_SESSION_GOAL);
  printRight(buf, 125, 15, 1);

  display.setCursor(3, 31);
  display.print("FOCUS");
  formatDuration(buf, sizeof(buf), todayFocusMin);
  display.setTextSize(2);
  display.setCursor(42, 27);
  display.print(buf);

  display.setTextSize(1);
  display.setCursor(3, 46);
  display.print("STREAK");
  uint16_t s = currentStreak();
  snprintf(buf, sizeof(buf), s == 1 ? "%u DAY" : "%u DAYS", s);
  display.setCursor(45, 46);
  display.print(buf);
  if (todaySessions >= DAILY_SESSION_GOAL)
    printRight("GOAL!", 125, 46, 1);

  drawProgressLine(3, 58, 122, t.tm_sec / 59.0f);
}

// ------------------------------------------------------
// FACE 3: ANALOG (no seconds)
// ------------------------------------------------------
void faceAnalog(const struct tm &t) {
  const int cx = 31, cy = 31, r = 30; // circle uses the full height
  display.drawCircle(cx, cy, r, W);

  for (int i = 0; i < 12; i++) {
    float a = i * (PI / 6.0f);
    int inner = (i % 3 == 0) ? r - 6 : r - 3;
    display.drawLine(cx + lroundf(sinf(a) * inner), cy - lroundf(cosf(a) * inner),
                     cx + lroundf(sinf(a) * (r - 1)),
                     cy - lroundf(cosf(a) * (r - 1)), W);
  }

  float hourA = ((t.tm_hour % 12) + t.tm_min / 60.0f) * (PI / 6.0f);
  float minA = t.tm_min * (PI / 30.0f);

  int hx = cx + lroundf(sinf(hourA) * 15), hy = cy - lroundf(cosf(hourA) * 15);
  display.drawLine(cx, cy, hx, hy, W); // thick hour hand
  display.drawLine(cx + 1, cy, hx + 1, hy, W);
  display.drawLine(cx, cy + 1, hx, hy + 1, W);
  display.drawLine(cx, cy, cx + lroundf(sinf(minA) * 23),
                   cy - lroundf(cosf(minA) * 23), W);
  display.fillCircle(cx, cy, 2, W);

  // Right column, spread over the full height
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d:%02d", to12h(t.tm_hour), t.tm_min);
  display.setTextSize(2);
  display.setCursor(66, 3);
  display.print(buf); // y 3..16

  display.setTextSize(1);
  display.setCursor(67, 26);
  display.print(DAY_SHORT[t.tm_wday]);
  snprintf(buf, sizeof(buf), "%s %02d", MONTH_SHORT[t.tm_mon], t.tm_mday);
  display.setCursor(67, 39);
  display.print(buf);
  display.setCursor(67, 52);
  display.print(amPm(t.tm_hour));
}

// ------------------------------------------------------
// Router (called by renderClockDisplay in the main sketch)
// ------------------------------------------------------
void drawWatchFace(const struct tm &t) {
  display.setTextColor(W);
  switch (currentFace) {
  case 1: faceFocus(t); break;
  case 2: faceAnalog(t); break;
  default: faceBig(t); break;
  }

  // Face name popup right after switching: "3/3 ANALOG"
  if ((int32_t)(faceLabelUntil - millis()) > 0) {
    char label[24];
    snprintf(label, sizeof(label), "%u/%u %s", currentFace + 1, FACE_COUNT,
             FACE_NAMES[currentFace]);
    display.fillRect(0, 25, 128, 13, W);
    display.setTextColor(B);
    drawCentered(label, 28, 1);
    display.setTextColor(W);
  }
}

#undef W
#undef B
