// ======================================================
// TIMER SCREENS  -  WORK / BREAK / SPECIAL
//
// Every timer screen shares one top bar:   <MODE>    <clock>    <STATUS>
//   MODE   = "WORK 3/4", "BREAK" or "SPECIAL"
//   STATUS = RUN, HOLD, DONE, SET, or "?" while asking to confirm
// Short (5 min) and long (15 min) breaks both show as "BREAK".
// The bottom line always says what is happening or what to press.
// ======================================================

// t == nullptr when the clock has not synced yet (shows "--:--")
void drawTopBar(const char *left, const char *right, const struct tm *t) {
  display.setTextSize(1);
  display.setCursor(3, 1);
  display.print(left);
  int leftEnd = 3 + (int)strlen(left) * 6;
  int rightStart = 125 - ((int)strlen(right) * 6 - 1);
  printRight(right, 125, 1, 1);

  char clk[8];
  if (t)
    snprintf(clk, sizeof(clk), "%d:%02d", to12h(t->tm_hour), t->tm_min);
  else
    snprintf(clk, sizeof(clk), "--:--");
  int clkW = (int)strlen(clk) * 6 - 1;
  display.setCursor((leftEnd + rightStart) / 2 - clkW / 2, 1);
  display.print(clk);

  display.drawFastHLine(3, 10, 123, SH110X_WHITE);
}

// Outlined progress bar on row y=45..50 (5px tall)
void drawTimerBar(int x, int w, float progress) {
  if (progress < 0)
    progress = 0;
  if (progress > 1)
    progress = 1;
  display.drawRect(x, 45, w, 5, SH110X_WHITE);
  int fillW = (int)(progress * (w - 4));
  if (fillW > 0)
    display.fillRect(x + 2, 47, fillW, 2, SH110X_WHITE);
}

// "ENDS AT 11:05 PM" (or a fallback when the clock isn't synced)
void endTimeText(char *buf, size_t len, const char *prefix, const struct tm *t,
                 uint32_t rem) {
  if (!t) {
    snprintf(buf, len, "RUNNING");
    return;
  }
  uint32_t endSec =
      (t->tm_hour * 3600UL + t->tm_min * 60UL + t->tm_sec + rem) % 86400UL;
  int h = endSec / 3600, m = (endSec / 60) % 60;
  snprintf(buf, len, "%s %d:%02d %s", prefix, to12h(h), m, amPm(h));
}

// White box with a small line + a big word (DONE / confirm screens)
void drawCenterBox(const char *small, const char *big) {
  display.fillRect(3, 13, 123, 37, SH110X_WHITE); // y 13..49
  display.setTextColor(SH110X_BLACK);
  drawCentered(small, 17, 1);
  drawCentered(big, 30, 2);
  display.setTextColor(SH110X_WHITE);
  display.setTextSize(1);
}

void renderPomodoroScreen(const struct tm *t) {
  bool isBreak = (currentState != STATE_WORK); // short or long: both "BREAK"
  uint8_t cycle = (pomodoroCount >= 4) ? 4 : (pomodoroCount + 1);
  char label[16], buf[28];
  if (isBreak)
    snprintf(label, sizeof(label), "BREAK");
  else
    snprintf(label, sizeof(label), "WORK %u/4", cycle);

  if (isConfirmingReset) {
    drawTopBar(label, "?", t);
    drawCenterBox(isBreak ? "SKIP THIS BREAK?" : "RESET THIS WORK?",
                  isBreak ? "SKIP" : "RESET");
    drawCentered("KNOB:YES    YEL:NO", 55, 1);
    return;
  }
  if (isAlarming) {
    drawTopBar(label, "DONE", t);
    drawCenterBox(isBreak ? "BREAK OVER" : "WORK COMPLETE", "DONE!");
    drawCentered(isBreak ? "YEL: START WORK" : "YEL: START BREAK", 55, 1);
    return;
  }

  drawTopBar(label, isRunning ? "RUN" : "HOLD", t);
  snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)(remainingSeconds / 60),
           (unsigned)(remainingSeconds % 60));
  drawCentered(buf, 14, 4);
  display.setTextSize(1);

  float progress = totalPhaseSeconds
                       ? (float)(totalPhaseSeconds - remainingSeconds) /
                             (float)totalPhaseSeconds
                       : 0;
  if (isBreak) {
    drawTimerBar(4, 120, progress);
  } else {
    for (int i = 0; i < 4; i++) { // 4-session cycle dots
      int x = 6 + i * 7;
      if (i < cycle)
        display.fillCircle(x, 47, 2, SH110X_WHITE);
      else
        display.drawCircle(x, 47, 2, SH110X_WHITE);
    }
    drawTimerBar(34, 90, progress);
  }

  bool fresh = !isRunning && remainingSeconds == totalPhaseSeconds;
  if (fresh)
    return; // not started yet: bottom line stays empty
  if (isRunning)
    endTimeText(buf, sizeof(buf), isBreak ? "WORK AT" : "ENDS AT", t,
                remainingSeconds);
  else
    snprintf(buf, sizeof(buf), "PAUSED  YEL:RESUME");
  drawCentered(buf, 55, 1);
}

void renderSpecialScreen(const struct tm *t) {
  char buf[28];
  if (isSpecialSetting) {
    drawTopBar("SPECIAL", "SET", t);
    snprintf(buf, sizeof(buf), "%02u:00", (unsigned)specialMinutes);
    drawCentered(buf, 14, 4);
    display.setTextSize(1);
    drawCentered("5 - 60 MIN", 45, 1);
    drawCentered("TURN:+-5M  PUSH:GO", 55, 1);
    return;
  }

  snprintf(buf, sizeof(buf), "SPECIAL %uM", (unsigned)specialMinutes);
  if (isConfirmingReset) {
    drawTopBar("SPECIAL", "?", t);
    drawCenterBox("RESET SPECIAL?", "RESET");
    drawCentered("KNOB:YES    YEL:NO", 55, 1);
    return;
  }
  if (isAlarming) {
    drawTopBar("SPECIAL", "DONE", t);
    drawCenterBox(buf, "DONE!");
    drawCentered("YEL: FINISH", 55, 1);
    return;
  }

  drawTopBar("SPECIAL", isRunning ? "RUN" : "HOLD", t);
  snprintf(buf, sizeof(buf), "%02u:%02u",
           (unsigned)(specialRemainingSeconds / 60),
           (unsigned)(specialRemainingSeconds % 60));
  drawCentered(buf, 14, 4);
  display.setTextSize(1);
  drawTimerBar(4, 120,
               specialTotalSeconds
                   ? (float)(specialTotalSeconds - specialRemainingSeconds) /
                         (float)specialTotalSeconds
                   : 0);
  if (isRunning)
    endTimeText(buf, sizeof(buf), "ENDS AT", t, specialRemainingSeconds);
  else
    snprintf(buf, sizeof(buf), "PAUSED  YEL:RESUME");
  drawCentered(buf, 55, 1);
}
