#include "ui.h"

#include <U8g2lib.h>
#include <Wire.h>

#include "battery_curve.h"
#include "config.h"
#include "radio.h"
#include "roster.h"
#include "stats.h"

namespace Ui {

namespace {
U8G2_SSD1306_128X64_NONAME_F_HW_I2C display(U8G2_R0, /*reset=*/U8X8_PIN_NONE);

// SettingsMenu: entered from Idle via long-press. Short press cycles through
// Name/Tone/Back (like the warning-send Menu below); long press commits to
// whichever is currently shown.
// Charging: entered/left by setChargingMode() (pushed from main.cpp's
// Power::isCharging() reading), never by the button -- see the CLAUDE.md
// note on the four places a State value must stay in sync with, and
// Charging's own comments at each of them (render(), the button switches,
// and tick(), which handles it via an early branch instead of an entry in
// its if-chain).
enum class State { BootChannelSelect, Idle, Menu, IncomingWarning, Rename, SettingsMenu, ToneMenu, DisplayMenu, SensitivityMenu, ChannelMenu, StatsScreen, RangeTest, DismissPrompt, Charging };
State state = State::Idle;
uint32_t stateEnteredMs = 0;

// Ordered by expected mid-ride frequency: muting for a cafe stop first, the
// tour statistics glance, then the tuning knobs (tone, display timeout,
// sensitivity), the rarely-changed group channel and name, the field-test
// tool, and back. The "Mute" label is rendered dynamically with the current
// state (see renderSettingsMenu()).
// All labels fit the 9x15 menu font's ~14-glyph-per-line budget;
// "Sensitivity" (11 chars) is the longest and still comfortably fits.
const char *kSettingsItemLabels[] = {"Mute",        "Stats", "Tone", "Display",
                                     "Sensitivity", "Channel", "Name", "Test",
                                     "Back"};
const size_t kSettingsItemCount = sizeof(kSettingsItemLabels) / sizeof(kSettingsItemLabels[0]);
constexpr size_t kSettingsItemMute = 0;
constexpr size_t kSettingsItemStats = 1;
constexpr size_t kSettingsItemTone = 2;
constexpr size_t kSettingsItemDisplay = 3;
constexpr size_t kSettingsItemSensitivity = 4;
constexpr size_t kSettingsItemChannel = 5;
constexpr size_t kSettingsItemName = 6;
constexpr size_t kSettingsItemTest = 7;
constexpr size_t kSettingsItemBack = 8;
size_t settingsIndex = 0;

// RangeTest ("Test" in settings): live RSSI readout for one chosen peer, the
// field tool for verifying real-world range and watching the self-calibrated
// falling-back floor track the group baseline (see README "Verification" and
// calibration.h). Index into the roster's slot order.
int rangeTestIndex = 0;

// Mute switch for all alert beeps. Deliberately NOT persisted: after a restart
// the device must never come up silently muted without the rider knowing --
// forgetting to unmute after a break is the exact failure this avoids. The
// idle screen shows a MUTE badge while active. Tone-menu test beeps bypass
// this on purpose (adjusting the frequency is pointless without hearing it).
bool muted = false;

// ToneMenu: the beep frequency being tentatively adjusted, only persisted on
// long-press confirm (see onButtonLongPress()). Initialized from the current
// persisted value when the menu is entered.
uint16_t toneMenuFreq = BEEP_FREQUENCY_HZ;

// DisplayMenu: index into OLED_TIMEOUT_STEPS_MS being tentatively adjusted,
// same tentative-until-confirmed pattern as the ToneMenu above.
size_t displayMenuIndex = 0;

// SensitivityMenu: "falling back" sensitivity step being tentatively
// adjusted, same tentative-until-confirmed pattern.
uint8_t sensMenuLevel = FALLING_BACK_SENSITIVITY_DEFAULT;

// ChannelMenu: radio group channel being tentatively adjusted, same pattern.
uint8_t channelMenuValue = 0;

// The four outgoing warning types, in send-menu order (matches
// Protocol::WarningType's declared order, which is deliberately the same).
const Protocol::WarningType kMenuItems[] = {
    Protocol::WarningType::CarBehind,
    Protocol::WarningType::HazardAhead,
    Protocol::WarningType::Stopping,
    Protocol::WarningType::Regroup,
};
const size_t kMenuItemCount = sizeof(kMenuItems) / sizeof(kMenuItems[0]);
size_t menuIndex = 0;

// Incoming-warning state. +1 spare so the buffer also fits the "#XXXX"
// fallback from Roster::nicknameFor() when the sender was never heard.
char incomingSenderNickname[Protocol::kNicknameFieldLen + 1] = {0};
Protocol::WarningType incomingType = Protocol::WarningType::CarBehind;

// Rename state: one character position at a time, cycled with a short click
// and confirmed with a long press -- the only text entry a single button can
// realistically do. Short click only ever cycles A-Z (letters only, no
// digits); a long press is how a space gets typed at all (it commits the
// current position and blanks the next one). Two blank positions in a row
// means "done" -- see renameConfirmChar().
const char kRenameAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
const size_t kRenameAlphabetLen = sizeof(kRenameAlphabet) - 1;
char renameBuf[Protocol::kNicknameFieldLen + 1] = {0};
uint8_t renamePos = 0;

// A short local toast ("> CAR BEHIND") shown on the idle screen's bottom
// line, competing with Roster's own join/drop/back events for whichever is
// more recent.
char toastBuf[24] = {0};
uint32_t toastMs = 0;

// One deferred re-transmission of the last sent warning, for loss resilience
// on a lossy RF link -- see config.h WARNING_REPEAT_DELAY_MS. If the *first*
// copy failed (duty-cycle budget / dead radio), the same mechanism doubles as
// a retry: pendingRepeatFirstFailed remembers that so a succeeding repeat can
// upgrade the "! NOT sent" toast to the normal success one.
uint8_t pendingRepeatBuf[Protocol::kMaxPacketLen];
size_t pendingRepeatLen = 0;
uint32_t pendingRepeatDueMs = 0;
bool pendingRepeatArmed = false;
bool pendingRepeatFirstFailed = false;
Protocol::WarningType pendingRepeatType = Protocol::WarningType::CarBehind;

// Drop-off reminder: while any (non-dismissed) rider stays dropped off, nudge
// again every DROPPED_OFF_REMINDER_INTERVAL_MS -- the wind can swallow the
// single long drop-off tone. The first reminder is just a short beep; from
// the second one on the idle screen turns into a prompt offering to remove
// the rider from the group (State::DismissPrompt).
bool dropReminderArmed = false;
uint32_t nextDropReminderMs = 0;
uint8_t dropReminderCycles = 0;
Roster::PeerInfo dismissCandidate; // the rider shown in the prompt

uint32_t lastRenderMs = 0;
const uint32_t kRenderThrottleMs = 200;

// OLED sleep: the display is off whenever nothing has happened recently, and
// wakes for a fixed window on button activity, an incoming warning, or a
// "falling back"/"dropped off" roster event. The window length is
// user-adjustable (0 = never sleep) -- see DeviceConfig::displayTimeoutMs().
bool displayIsOn = true;
uint32_t displayWakeUntilMs = 0;
// Roster::lastAlertGeneration() we've already reacted to, so tick() only
// wakes/beeps once per new such event. A counter, not the alert's
// timestamp: two alerts logged in the same millisecond (e.g. two peers
// dropping in one roster tick) would be indistinguishable by timestamp and
// the second one would silently swallow its wake+beep.
uint32_t lastSeenAlertGeneration = 0;

// Set by main.cpp right before each Ui::tick() so the idle screen can show
// the battery percentage without ui.cpp depending on the power module
// directly -- data flows one way (main.cpp polls Power, pushes here) instead
// of adding a cross-module dependency.
uint8_t batteryPercentForDisplay = 0;
bool batteryAvailableForDisplay = false;
bool batteryLowForDisplay = false;

// Charging screen readings, pushed by setChargingMode() -- only meaningful
// while state == State::Charging.
uint8_t chargingPercentForDisplay = 0;
uint16_t chargingMillivoltsForDisplay = 0;
int16_t chargingCurrentMaForDisplay = 0;

void showToast(const char *text) {
  strncpy(toastBuf, text, sizeof(toastBuf) - 1);
  toastBuf[sizeof(toastBuf) - 1] = '\0';
  toastMs = millis();
}

// Non-blocking: tone() just queues a message for the core's own FreeRTOS tone
// task and returns immediately, so queuing a whole beep-gap-beep-gap-beep
// sequence up front is safe to call from the tight main loop() -- the task
// plays it back on its own time, one queued step at a time. A frequency of 0
// is how the gaps go silent (same mechanism noTone() uses internally). Each
// event gets its own count/duration so the three are tellable apart by ear:
// 2 short = incoming warning, 3 short = falling back, 1 long = dropped off.
void beepPattern(uint8_t count, uint32_t toneDurationMs) {
  if (muted) {
    return;
  }
  uint16_t freq = DeviceConfig::beepFrequencyHz();
  for (uint8_t i = 0; i < count; i++) {
    tone(PIN_PIEZO, freq, toneDurationMs);
    if (i + 1 < count) {
      tone(PIN_PIEZO, 0, BEEP_GAP_MS);
    }
  }
}

// Extends (or (re)starts) the display's on-window. Call this on every
// interaction/event worth showing -- not just when it was actually asleep --
// so an active rider never sees it blank out mid-interaction.
// displayWakeUntilMs is meaningless while the timeout is "Nie" (0) -- tick()
// short-circuits before ever comparing against it in that case.
//
// The charging screen uses its own fixed CHARGING_SCREEN_TIMEOUT_MS instead
// of DeviceConfig::displayTimeoutMs() -- the rider's normal setting may be
// "never", but the whole point of charging mode is minimizing power draw, so
// it always sleeps after 10 s regardless. This is also what makes a button
// press reactivate the charging screen for free: the existing
// swallow-first-press wake path in onButtonClick()/onButtonLongPress() just
// calls wakeDisplay() same as any other state.
void wakeDisplay() {
  uint32_t windowMs =
      state == State::Charging ? CHARGING_SCREEN_TIMEOUT_MS : DeviceConfig::displayTimeoutMs();
  displayWakeUntilMs = millis() + windowMs;
  if (!displayIsOn) {
    display.setPowerSave(0);
    displayIsOn = true;
  }
}

void sleepDisplay() {
  display.setPowerSave(1);
  displayIsOn = false;
}

void sendWarning(Protocol::WarningType type) {
  uint8_t buf[Protocol::kMaxPacketLen];
  size_t len = Protocol::encodeWarning(buf, DeviceConfig::nodeId(), DeviceConfig::nextSeq(), type);
  bool sent = Radio::send(buf, len);

  // Arm one repeat copy a little later, in case the first one collided or was
  // out of range for a marginal peer. Armed even when the first copy never
  // left the antenna -- then it is simply the retry.
  memcpy(pendingRepeatBuf, buf, len);
  pendingRepeatLen = len;
  pendingRepeatDueMs = millis() + WARNING_REPEAT_DELAY_MS;
  pendingRepeatArmed = true;
  pendingRepeatFirstFailed = !sent;
  pendingRepeatType = type;

  if (sent) {
    Stats::countWarningSent();
    char toast[24];
    snprintf(toast, sizeof(toast), "> %s", Protocol::warningLabel(type));
    showToast(toast);
    // No beep on success, deliberately: the sender already sees the toast/display
    // right now, so an audible confirmation of their own action would be redundant.
    // beepPattern() is reserved for things worth an audible nudge precisely because
    // you might not be looking -- an incoming warning, or a falling-back/dropped-off event.
  } else {
    // The rider must never believe a warning went out when it didn't -- this is
    // the one own-action case that *does* beep, since eyes may be on the road.
    showToast("! NOT sent");
    beepPattern(1, BEEP_DURATION_MS);
  }
}

void enterIdle() {
  state = State::Idle;
  stateEnteredMs = millis();
}

void enterMenu() {
  state = State::Menu;
  menuIndex = 0;
  stateEnteredMs = millis();
}

void enterRangeTest() {
  state = State::RangeTest;
  rangeTestIndex = 0;
  stateEnteredMs = millis();
}

void enterSettingsMenu() {
  state = State::SettingsMenu;
  settingsIndex = 0;
  stateEnteredMs = millis();
}

void enterToneMenu() {
  state = State::ToneMenu;
  stateEnteredMs = millis();
  toneMenuFreq = DeviceConfig::beepFrequencyHz();
  // Snap onto the 100 Hz grid (belt to the NVS validation's braces): the menu
  // shows the frequency as a 0..10 step, so an off-grid value must not survive
  // into the display math.
  toneMenuFreq = BEEP_FREQUENCY_MIN_HZ +
                 ((toneMenuFreq - BEEP_FREQUENCY_MIN_HZ) / BEEP_FREQUENCY_STEP_HZ) * BEEP_FREQUENCY_STEP_HZ;
  tone(PIN_PIEZO, toneMenuFreq, BEEP_TEST_DURATION_MS); // preview the starting value
}

void enterSensitivityMenu() {
  state = State::SensitivityMenu;
  stateEnteredMs = millis();
  sensMenuLevel = DeviceConfig::fallingBackSensitivity();
  // No preview here, unlike the tone menu -- there is nothing to hear.
}

void enterChannelMenu() {
  state = State::ChannelMenu;
  stateEnteredMs = millis();
  channelMenuValue = DeviceConfig::channel();
}

// Applies a changed channel and forgets everything heard on the old one --
// peers rostered on the previous channel would otherwise linger and "reissen
// ab" minutes after the switch. Shared by the boot selection and the
// settings menu.
void commitChannel(uint8_t newChannel) {
  if (newChannel != DeviceConfig::channel()) {
    DeviceConfig::setChannel(newChannel);
    Radio::applyChannel(newChannel);
    Roster::begin();
  }
}

void confirmBootChannel() {
  commitChannel(channelMenuValue);
  enterIdle();
}

void enterStatsScreen() {
  state = State::StatsScreen;
  stateEnteredMs = millis();
}

void enterDismissPrompt() {
  if (!Roster::longestDropped(dismissCandidate)) {
    return; // everyone came back since the reminder fired
  }
  state = State::DismissPrompt;
  stateEnteredMs = millis();
}

void enterDisplayMenu() {
  state = State::DisplayMenu;
  stateEnteredMs = millis();
  displayMenuIndex = 0;
  for (size_t i = 0; i < OLED_TIMEOUT_STEP_COUNT; i++) {
    if (OLED_TIMEOUT_STEPS_MS[i] == DeviceConfig::displayTimeoutMs()) {
      displayMenuIndex = i;
      break;
    }
  }
}

void enterRename() {
  state = State::Rename;
  stateEnteredMs = millis();
  renamePos = 0;
  memset(renameBuf, ' ', Protocol::kNicknameFieldLen);
  renameBuf[Protocol::kNicknameFieldLen] = '\0';
}

void renameAdvanceChar() {
  // kRenameAlphabetLen - 1 as the "not found" starting point means a blank
  // position's first click lands on the alphabet's first symbol ('A'), not
  // its second -- a space itself never appears in this rotation.
  size_t idx = kRenameAlphabetLen - 1;
  for (size_t i = 0; i < kRenameAlphabetLen; i++) {
    if (kRenameAlphabet[i] == renameBuf[renamePos]) {
      idx = i;
      break;
    }
  }
  idx = (idx + 1) % kRenameAlphabetLen;
  renameBuf[renamePos] = kRenameAlphabet[idx];
  stateEnteredMs = millis();
}

// True once a long press would save & exit instead of just confirming and
// moving on -- either two blank positions in a row, or the last position.
// Shared by renameConfirmChar() (what actually happens) and renderRename()
// (the footer hint), so the two can never drift apart.
bool renameWouldFinish() {
  bool twoBlanksInRow = renamePos > 0 && renameBuf[renamePos] == ' ' && renameBuf[renamePos - 1] == ' ';
  bool atLastPosition = renamePos + 1 >= Protocol::kNicknameFieldLen;
  return twoBlanksInRow || atLastPosition;
}

void saveRenameAndExit(size_t contentLen) {
  char trimmed[Protocol::kNicknameFieldLen + 1];
  memcpy(trimmed, renameBuf, contentLen);
  trimmed[contentLen] = '\0';
  for (int i = static_cast<int>(contentLen) - 1; i >= 0 && trimmed[i] == ' '; i--) {
    trimmed[i] = '\0';
  }
  if (trimmed[0] != '\0') {
    DeviceConfig::setNickname(trimmed);
  }
  enterIdle();
}

void renameConfirmChar() {
  // A long press always commits the current position, whatever it holds --
  // a real character if it was cycled, or a space if it wasn't touched.
  if (renameWouldFinish()) {
    saveRenameAndExit(renamePos + 1);
    return;
  }
  renamePos++;
  renameBuf[renamePos] = ' '; // the newly-entered position always starts blank
  stateEnteredMs = millis();
}

// A peer's nickname with its status baked into the string itself, so it
// stays readable even when columns touch: "!NAME!" = signal fading (the same
// fallingBack flag that drives the "falling back" beep -- exclamation marks
// as the active warning), "(NAME)" = dropped off (parenthesized like an
// absentee), " NAME" = fine. The leading space keeps all first
// name-characters vertically aligned. Max 5 name chars + 2 decoration = 7.
void decorateNickname(char *out, size_t outLen, const Roster::PeerInfo &p) {
  const char *fmt = p.droppedOff ? "(%s)" : (p.fallingBack ? "!%s!" : " %s");
  snprintf(out, outLen, fmt, p.nickname);
}

void renderIdle() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, DeviceConfig::nickname());

  // Radio group channel, one blank column right of the name -- a permanent
  // reminder of which of the 10 channels this device is on, since it
  // otherwise only shows up buried in the settings menu.
  int leftEndX = 6 * static_cast<int>(strlen(DeviceConfig::nickname()));
  char chStr[6];
  snprintf(chStr, sizeof(chStr), "CH%u", DeviceConfig::channel());
  int chX = leftEndX + 6;
  display.drawStr(chX, 9, chStr);
  leftEndX = chX + 6 * static_cast<int>(strlen(chStr));

  // Right-aligned header block: "active/total" rider counter, then own battery.
  int rightX = 128;
  if (batteryAvailableForDisplay) {
    // The '!' prefix is the low-battery nag -- the dedicated warning row the
    // idle screen used to have now belongs to the rider list. The wake+beep
    // on the rising edge lives on in setBatteryStatusForDisplay().
    char battStr[8];
    snprintf(battStr, sizeof(battStr), "%s%d%%", batteryLowForDisplay ? "!" : "",
             batteryPercentForDisplay);
    rightX -= 6 * static_cast<int>(strlen(battStr));
    display.drawStr(rightX, 9, battStr);
  } // no INA219 -> draw nothing rather than a misleading "0%"

  int total = Roster::totalCount();
  if (total > 0) {
    // Group-style count, this device included: two riders out together read
    // "2/2", not "1/1". The header answers "how big is the group, how many
    // are connected" -- even though the device can only ever *hear* the
    // others (it does not appear in its own roster).
    char countStr[8];
    snprintf(countStr, sizeof(countStr), "%d/%d", Roster::activeCount() + 1, total + 1);
    rightX -= 6 * (static_cast<int>(strlen(countStr)) + 1); // one blank column as gap
    display.drawStr(rightX, 9, countStr);
  }

  if (muted) {
    // Centered in whatever is free between the name/channel block and the
    // right block, nudged right when the counters get wide.
    int x = (leftEndX + rightX) / 2 - (6 * 5) / 2;
    if (x < leftEndX + 3) {
      x = leftEndX + 3;
    }
    display.drawStr(x, 9, "MUTE");
  }

  display.drawHLine(0, 12, 128);

  if (total == 0) {
    display.setFont(u8g2_font_9x15B_tf);
    display.drawStr(0, 34, "Alone");
  } else {
    // The rider list, weakest signal first -- the riders at risk are the ones
    // this device exists for, so they are the ones that always fit. Dropped-off
    // peers sort as weakest of all (their rssiDbm is the stale pre-drop EMA,
    // deliberately not used as the key). Insertion sort: stable, and n <= 16.
    Roster::PeerInfo infos[MAX_PEERS];
    int n = 0;
    while (n < MAX_PEERS && Roster::peerInfo(n, infos[n])) {
      n++;
    }
    auto key = [](const Roster::PeerInfo &p) {
      return p.droppedOff ? INT16_MIN : p.rssiDbm;
    };
    for (int i = 1; i < n; i++) {
      Roster::PeerInfo item = infos[i];
      int j = i - 1;
      while (j >= 0 && key(infos[j]) > key(item)) {
        infos[j + 1] = infos[j];
        j--;
      }
      infos[j + 1] = item;
    }

    // Layout adapts to the group size: few riders get a roomy one-per-row
    // view including the smoothed RSSI, mid-size groups trade the number for
    // a second name column, and past 8 the font drops a size so a third
    // column fits with real gaps. Overflow shows only the weakest.
    //
    // First baselines are chosen so the topmost glyph row lands at y >= 16:
    // the common 0.96" SSD1306 modules are two-colored panels whose rows
    // 0..15 can only render yellow (the rest blue) -- the header row owns
    // that yellow strip, the rider list must not bleed into it. 6x10 glyphs
    // reach 7 rows above the baseline, 5x7 glyphs 6.
    if (n <= 4) {
      display.setFont(u8g2_font_6x10_tf);
      for (int i = 0; i < n; i++) {
        char deco[Protocol::kNicknameFieldLen + 3];
        decorateNickname(deco, sizeof(deco), infos[i]);
        // Name, smoothed RSSI, and the peer's battery from its heartbeat
        // ("--" if no INA219 is fitted there). For a dropped-off peer the
        // RSSI is meaningless ("---") but the last known battery still tells
        // whether their device simply ran out of juice.
        char line[22];
        int len;
        if (infos[i].droppedOff) {
          len = snprintf(line, sizeof(line), "%-7s  ---", deco);
        } else {
          len = snprintf(line, sizeof(line), "%-7s %4d", deco, infos[i].rssiDbm);
        }
        if (infos[i].batteryMillivolts > 0) {
          snprintf(line + len, sizeof(line) - len, " %3u%%",
                   batteryPercentFromMillivolts(infos[i].batteryMillivolts));
        } else {
          snprintf(line + len, sizeof(line) - len, "   --");
        }
        display.drawStr(0, 23 + i * 10, line);
      }
    } else {
      const bool threeCols = n > 8;
      const int cols = threeCols ? 3 : 2;
      const int colWidthPx = threeCols ? 44 : 64;
      const int rowHeightPx = threeCols ? 8 : 10;
      const int firstBaselineY = threeCols ? 22 : 23;
      const int maxRows = threeCols ? 5 : 4;
      display.setFont(threeCols ? u8g2_font_5x7_tf : u8g2_font_6x10_tf);
      int shown = n < cols * maxRows ? n : cols * maxRows;
      for (int i = 0; i < shown; i++) {
        char deco[Protocol::kNicknameFieldLen + 3];
        decorateNickname(deco, sizeof(deco), infos[i]);
        display.drawStr((i % cols) * colWidthPx, firstBaselineY + (i / cols) * rowHeightPx, deco);
      }
    }
  }

  // Bottom line: whichever of the local toast or a roster event is freshest.
  const char *rosterEvent = Roster::lastEventText();
  uint32_t rosterMs = Roster::lastEventTimestampMs();
  const char *bottomText = nullptr;
  uint32_t bottomMs = 0;
  // Signed difference, not a direct >=: both are absolute millis() stamps and
  // a direct compare inverts across the ~49-day wraparound (same idiom as the
  // deadlines in tick()).
  if (static_cast<int32_t>(toastMs - rosterMs) >= 0 && toastBuf[0] != '\0') {
    bottomText = toastBuf;
    bottomMs = toastMs;
  } else if (rosterEvent != nullptr) {
    bottomText = rosterEvent;
    bottomMs = rosterMs;
  }
  if (bottomText != nullptr) {
    display.setFont(u8g2_font_6x10_tf);
    char line[28];
    uint32_t ageS = (millis() - bottomMs) / 1000;
    snprintf(line, sizeof(line), "%s (%lus)", bottomText, static_cast<unsigned long>(ageS));
    display.drawStr(0, 61, line);
  }
}

void renderMenu() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Send warning:");
  display.drawHLine(0, 12, 128);

  display.setFont(u8g2_font_9x15B_tf);
  display.drawStr(0, 34, Protocol::warningLabel(kMenuItems[menuIndex]));

  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 61, "short=next long=send");
}

// Stylized warning icons for renderIncoming(), one per Protocol::WarningType.
// Drawn with plain U8g2 vector primitives (matches the rest of this file --
// no XBM/bitmap assets anywhere) into a shared ~28px-tall box, `top` being
// its top row and `cx` its horizontal center. Trial replacement for the
// previous big-text-only rendering (see git history): a glance at a shape
// reads faster mid-ride than a word does, so the icon now carries the
// primary meaning and the original text label drops to a small caption.
//
// A couple of shapes use the "fill then erase" trick to get an outline or a
// chamfered corner out of U8g2's filled-only primitives (drawBox/drawTriangle
// have no unfilled counterpart at this size): draw solid in color 1, cut the
// unwanted part away by drawing over it in color 0, then switch back to 1
// before drawing anything that belongs on top.

// CarBehind: an approaching-arrow chevron over a small car silhouette --
// "something behind you, closing in."
void drawWarnIconCarBehind(int cx, int top) {
  display.setDrawColor(1);
  display.drawTriangle(cx, top, cx - 7, top + 7, cx + 7, top + 7); // chevron
  display.drawRBox(cx - 9, top + 8, 18, 8, 2);                     // cabin
  display.drawRBox(cx - 16, top + 14, 32, 10, 2);                  // body
  display.drawDisc(cx - 9, top + 25, 3);                           // wheels
  display.drawDisc(cx + 9, top + 25, 3);
}

// HazardAhead: the universal warning triangle with an exclamation mark.
// The outline is a filled triangle with a smaller filled triangle of the
// opposite color cut out of its middle.
void drawWarnIconHazard(int cx, int top) {
  display.setDrawColor(1);
  display.drawTriangle(cx, top, cx - 20, top + 27, cx + 20, top + 27);
  display.setDrawColor(0);
  display.drawTriangle(cx, top + 6, cx - 14, top + 24, cx + 14, top + 24);
  display.setDrawColor(1);
  display.drawBox(cx - 2, top + 11, 4, 9);
  display.drawDisc(cx, top + 24, 2);
}

// Stopping: a stop-sign octagon -- a filled square with its four corners
// chamfered off by erasing a small triangle at each one.
void drawWarnIconStopping(int cx, int top) {
  display.setDrawColor(1);
  display.drawBox(cx - 14, top, 28, 28);
  display.setDrawColor(0);
  display.drawTriangle(cx - 14, top, cx - 8, top, cx - 14, top + 6);
  display.drawTriangle(cx + 8, top, cx + 14, top, cx + 14, top + 6);
  display.drawTriangle(cx - 14, top + 22, cx - 14, top + 28, cx - 8, top + 28);
  display.drawTriangle(cx + 14, top + 22, cx + 8, top + 28, cx + 14, top + 28);
  display.setDrawColor(1);
}

// Regroup: a small cluster of person glyphs (head disc + tapering-body
// triangle) -- "come together / wait as a group."
void drawWarnIconRegroup(int cx, int top) {
  display.setDrawColor(1);
  const int xs[] = {cx - 14, cx, cx + 14};
  const int ys[] = {top + 2, top + 6, top + 2}; // center one drawn "closer"
  for (int i = 0; i < 3; ++i) {
    int x = xs[i];
    int y = ys[i];
    display.drawDisc(x, y + 3, 3);
    display.drawTriangle(x - 6, y + 18, x + 6, y + 18, x, y + 7);
  }
}

// Attention: a bold "!" inside a ring -- deliberately distinct from the
// hazard triangle since this is the blind double-click emergency gesture,
// generic on purpose (see WarningType::Attention).
void drawWarnIconAttention(int cx, int top) {
  display.setDrawColor(1);
  display.drawDisc(cx, top + 14, 14);
  display.setDrawColor(0);
  display.drawDisc(cx, top + 14, 11);
  display.setDrawColor(1);
  display.drawBox(cx - 2, top + 5, 4, 12);
  display.drawDisc(cx, top + 21, 2);
}

void drawWarnIcon(Protocol::WarningType type, int cx, int top) {
  switch (type) {
    case Protocol::WarningType::CarBehind:
      drawWarnIconCarBehind(cx, top);
      return;
    case Protocol::WarningType::HazardAhead:
      drawWarnIconHazard(cx, top);
      return;
    case Protocol::WarningType::Stopping:
      drawWarnIconStopping(cx, top);
      return;
    case Protocol::WarningType::Regroup:
      drawWarnIconRegroup(cx, top);
      return;
    case Protocol::WarningType::Attention:
      drawWarnIconAttention(cx, top);
      return;
  }
  // Defensive fallback: Protocol::decode() already rejects any on-wire byte
  // outside the enum, so this only guards against an in-process bad value.
  drawWarnIconAttention(cx, top);
}

// Full-screen alert: deliberately built around the two-tone panel rather than
// fighting it. The yellow strip (rows 0-15) answers "who" -- the affected
// rider's name, centered and bold. The blue region below answers "what" --
// a stylized icon for the warning type (trial: replaces the old big text
// label, see drawWarnIcon() above), with the original short label kept as a
// small caption underneath so meaning stays unambiguous while riders learn
// the icons. No "WARNING from" prefix: taking over the whole screen plus the
// beep pattern already make the context unambiguous, so that space goes to a
// bigger name. Stays up for the full UI_INCOMING_DISPLAY_MS (see kTimeouts);
// a short click dismisses it throughout.
void renderIncoming() {
  display.setFont(u8g2_font_9x15B_tf);
  int nameW = display.getStrWidth(incomingSenderNickname);
  int nameX = (128 - nameW) / 2;
  if (nameX < 0) {
    nameX = 0;
  }
  display.drawStr(nameX, 12, incomingSenderNickname);

  drawWarnIcon(incomingType, /*cx=*/64, /*top=*/17);

  display.setFont(u8g2_font_6x10_tf);
  const char *label = Protocol::warningLabel(incomingType);
  display.drawStr((128 - display.getStrWidth(label)) / 2, 58, label);
}

void renderRename() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Change name:");
  display.drawHLine(0, 12, 128);

  display.setFont(u8g2_font_9x15B_tf);
  display.drawStr(0, 34, renameBuf);

  // Highlight the character currently being cycled: a solid box, then that
  // one glyph re-drawn in the inverse color on top of it.
  const int kCellW = 9; // u8g2_font_9x15B_tf is a fixed 9px-wide font
  const int cursorX = renamePos * kCellW;
  display.setDrawColor(1);
  display.drawBox(cursorX, 20, kCellW, 16);
  display.setDrawColor(0);
  char oneChar[2] = {renameBuf[renamePos], '\0'};
  display.drawStr(cursorX, 34, oneChar);
  display.setDrawColor(1);

  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 61, renameWouldFinish() ? "long=done" : "short=char long=OK");
}

void renderSettingsMenu() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Settings:");
  display.drawHLine(0, 12, 128);

  display.setFont(u8g2_font_9x15B_tf);
  if (settingsIndex == kSettingsItemMute) {
    char label[16];
    snprintf(label, sizeof(label), "Mute: %s", muted ? "ON" : "OFF");
    display.drawStr(0, 34, label);
  } else {
    display.drawStr(0, 34, kSettingsItemLabels[settingsIndex]);
  }

  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 61, "short=next long=select");
}

void renderRangeTest() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Range test:");
  display.drawHLine(0, 12, 128);

  Roster::PeerInfo p;
  if (!Roster::peerInfo(rangeTestIndex, p)) {
    rangeTestIndex = 0;
    if (!Roster::peerInfo(0, p)) {
      display.drawStr(0, 34, "(nobody heard)");
      display.drawStr(0, 61, "long=exit");
      return;
    }
  }

  // Big readout: name + fast-smoothed RSSI, marked with the same "!NAME!"/
  // "(NAME)" convention as the rider list (decorateNickname()) but keyed on
  // this device's own *local* verdict (p.localFallingBack), not the
  // group-consensus-gated p.fallingBack -- this screen exists specifically to
  // calibrate the local heuristic, so it shows what this device itself is
  // seeing even if the group hasn't (yet, or ever, with too few observers)
  // corroborated it.
  display.setFont(u8g2_font_9x15B_tf);
  char deco[18];
  const char *markerFmt = p.droppedOff ? "(%s)" : (p.localFallingBack ? "!%s!" : "%s");
  snprintf(deco, sizeof(deco), markerFmt, p.nickname);
  char big[26];
  snprintf(big, sizeof(big), "%s %d", deco, p.rssiDbm);
  display.drawStr(0, 34, big);

  // Two compact calibration lines in the small ruler font (u8g2_font_4x6_tf,
  // also used by drawLevelRuler() below) -- there's no room for two more
  // full 6x10 lines above the footer, and this detail is meant to be read
  // stopped at the roadside while calibrating, not at a glance while riding.
  display.setFont(u8g2_font_4x6_tf);
  char calLine1[32];
  if (p.droppedOff) {
    uint32_t ageS = (millis() - p.lastSeenMs) / 1000;
    snprintf(calLine1, sizeof(calLine1), "DROPPED  %lus ago", static_cast<unsigned long>(ageS));
  } else {
    // trend = fast EMA minus slow EMA -- the same quantity onHeartbeat()
    // compares against -RSSI_FALLING_BACK_DROP_DB; negative means sagging
    // away from this peer's own baseline, regardless of the group floor.
    int trend = p.rssiDbm - p.rssiSlowDbm;
    snprintf(calLine1, sizeof(calLine1), "raw %d dBm   trend %+d dB", p.lastRawRssiDbm, trend);
  }
  display.drawStr(0, 44, calLine1);

  // Group baseline + the floor actually being judged against right now (see
  // Roster::groupBaselineDbm()/activeFloorDbm(), calibration.h) -- shown
  // regardless of whether the *subject* above is dropped, since both are
  // properties of the group, not of any one peer.
  char calLine2[32];
  if (Roster::baselineEstablished()) {
    snprintf(calLine2, sizeof(calLine2), "base %d dBm   floor %d dBm", Roster::groupBaselineDbm(),
             Roster::activeFloorDbm());
  } else {
    snprintf(calLine2, sizeof(calLine2), "base n/a (need %d+ peers)  floor %d", CAL_MIN_PEERS_FOR_BASELINE,
             Roster::activeFloorDbm());
  }
  display.drawStr(0, 53, calLine2);

  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 61, "short=rider long=exit");
}

// Ruler-style scale shared by the tone and sensitivity menus: a baseline with
// one tick per step, labels 0..10 underneath, and a filled triangle pointing
// at the active step. Geometry (all glyph rows >= 16, below the two-color
// panel's yellow strip; the standard footer at baseline 61 stays clear):
// value line baseline 26, cursor rows 31-36, ruler line y=38, ticks 39-42,
// labels (4x6 font) baseline 50. Leaves the display in the 4x6 font --
// callers draw their remaining text with an explicit setFont, as everywhere.
void drawLevelRuler(uint8_t activeLevel) {
  // The geometry (12 px tick spacing spanning x = 4..124 of the 128 px panel)
  // is laid out for exactly the 11 steps 0..10 -- a different step count
  // needs a new layout, not just a changed loop bound.
  static_assert(FALLING_BACK_SENSITIVITY_MAX == 10, "ruler layout assumes steps 0..10");
  const int kFirstTickX = 4;
  const int kTickSpacingPx = 12;
  display.drawHLine(kFirstTickX, 38, kTickSpacingPx * FALLING_BACK_SENSITIVITY_MAX + 1);
  display.setFont(u8g2_font_4x6_tf);
  for (uint8_t i = 0; i <= FALLING_BACK_SENSITIVITY_MAX; i++) {
    int x = kFirstTickX + kTickSpacingPx * i;
    display.drawVLine(x, 39, 4);
    char label[4];
    snprintf(label, sizeof(label), "%u", i);
    // Roughly centered under the tick: 3 px glyph -> 1 px left, "10" -> 3 px
    // (its 7 px still end left of x = 128).
    display.drawStr(x - (i < 10 ? 1 : 3), 50, label);
  }
  int cursorX = kFirstTickX + kTickSpacingPx * activeLevel;
  display.drawTriangle(cursorX - 3, 31, cursorX + 3, 31, cursorX, 36);
}

void renderToneMenu() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Set tone:");
  display.drawHLine(0, 12, 128);

  // Same 0..10 legend as the sensitivity menu (deliberately no Hz here --
  // the ear judges the test beep, the number is just a position to remember).
  uint8_t level = static_cast<uint8_t>((toneMenuFreq - BEEP_FREQUENCY_MIN_HZ) / BEEP_FREQUENCY_STEP_HZ);
  char valueStr[12];
  snprintf(valueStr, sizeof(valueStr), "Level %u", level);
  display.drawStr(0, 26, valueStr);
  drawLevelRuler(level);

  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 61, "short=change long=OK");
}

void renderSensitivityMenu() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Sensitivity:");
  display.drawHLine(0, 12, 128);

  char valueStr[12];
  snprintf(valueStr, sizeof(valueStr), "Level %u", sensMenuLevel);
  display.drawStr(0, 26, valueStr);
  drawLevelRuler(sensMenuLevel);

  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 61, "short=change long=OK");
}

void renderStatsScreen() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Stats:");
  // Right-aligned firmware version; long between-release strings
  // ("v0.1.0-3-g...") clip at the panel edge -- the full string is always in
  // the serial boot line and the `status` output.
  int verX = 128 - 6 * static_cast<int>(strlen(FIRMWARE_VERSION));
  if (verX < 66) {
    verX = 66; // keep clear of the "Stats:" label, clip the tail instead
  }
  display.drawStr(verX, 9, FIRMWARE_VERSION);
  display.drawHLine(0, 12, 128);

  uint32_t upMin = millis() / 60000UL;
  char line[22];
  snprintf(line, sizeof(line), "Ride time  %lu:%02luh", static_cast<unsigned long>(upMin / 60),
           static_cast<unsigned long>(upMin % 60));
  display.drawStr(0, 23, line);
  snprintf(line, sizeof(line), "Sent           %4lu",
           static_cast<unsigned long>(Stats::warningsSent()));
  display.drawStr(0, 33, line);
  snprintf(line, sizeof(line), "Received       %4lu",
           static_cast<unsigned long>(Stats::warningsReceived()));
  display.drawStr(0, 43, line);
  snprintf(line, sizeof(line), "Dropped        %4lu", static_cast<unsigned long>(Stats::dropOffs()));
  display.drawStr(0, 53, line);

  display.drawStr(0, 61, "long=back");
}

void renderBootChannelSelect() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Select channel:");
  display.drawHLine(0, 12, 128);

  display.setFont(u8g2_font_9x15B_tf);
  char chStr[12];
  snprintf(chStr, sizeof(chStr), "Channel %u", channelMenuValue);
  display.drawStr(0, 34, chStr);

  display.setFont(u8g2_font_6x10_tf);
  uint32_t elapsed = millis() - stateEnteredMs;
  uint32_t remainingS = elapsed >= BOOT_CHANNEL_SELECT_TIMEOUT_MS
                            ? 0
                            : (BOOT_CHANNEL_SELECT_TIMEOUT_MS - elapsed + 999) / 1000;
  char detail[24];
  snprintf(detail, sizeof(detail), "Starting in %lus ...", static_cast<unsigned long>(remainingS));
  display.drawStr(0, 46, detail);
  display.drawStr(0, 61, "short=change long=OK");
}

void renderChannelMenu() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Radio channel:");
  display.drawHLine(0, 12, 128);

  display.setFont(u8g2_font_9x15B_tf);
  char chStr[12];
  snprintf(chStr, sizeof(chStr), "Channel %u", channelMenuValue);
  display.drawStr(0, 34, chStr);

  display.setFont(u8g2_font_6x10_tf);
  // Different channels never hear each other -- worth spelling out right in
  // the menu, a mismatch looks exactly like everyone dropping off.
  display.drawStr(0, 46, "all devices must match!");
  display.drawStr(0, 61, "short=change long=OK");
}

void renderDismissPrompt() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Still dropped off:");
  display.drawHLine(0, 12, 128);

  char deco[Protocol::kNicknameFieldLen + 3];
  decorateNickname(deco, sizeof(deco), dismissCandidate);
  display.setFont(u8g2_font_9x15B_tf);
  display.drawStr(0, 34, deco);

  display.setFont(u8g2_font_6x10_tf);
  char detail[24];
  uint32_t ageMin = (millis() - dismissCandidate.lastSeenMs) / 60000UL;
  snprintf(detail, sizeof(detail), "gone %lu min", static_cast<unsigned long>(ageMin));
  display.drawStr(0, 46, detail);

  display.drawStr(0, 61, "short=keep long=remove");
}

void renderDisplayMenu() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Display off after:");
  display.drawHLine(0, 12, 128);

  display.setFont(u8g2_font_9x15B_tf);
  display.drawStr(0, 34, OLED_TIMEOUT_LABELS[displayMenuIndex]);

  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 61, "short=change long=OK");
}

void renderCharging() {
  display.setFont(u8g2_font_6x10_tf);
  display.drawStr(0, 9, "Charging");
  // Plain text badge, right-aligned in the yellow strip -- same mechanism as
  // the "MUTE" badge in renderIdle(), not a hand-drawn icon: a small vector
  // glyph (originally a two-triangle lightning bolt) doesn't render cleanly
  // at this resolution on the real two-tone panel.
  display.drawStr(128 - 6 * 3, 9, "USB");
  display.drawHLine(0, 12, 128);

  display.setFont(u8g2_font_9x15B_tf);
  char pctStr[6];
  snprintf(pctStr, sizeof(pctStr), "%u%%", chargingPercentForDisplay);
  display.drawStr(0, 34, pctStr);

  display.setFont(u8g2_font_6x10_tf);
  char detail[24];
  snprintf(detail, sizeof(detail), "%u.%02uV  %dmA", chargingMillivoltsForDisplay / 1000,
           (chargingMillivoltsForDisplay % 1000) / 10, chargingCurrentMaForDisplay);
  display.drawStr(0, 46, detail);

  display.drawStr(0, 61, DeviceConfig::nickname());
}

void render() {
  display.clearBuffer();
  switch (state) {
    case State::BootChannelSelect:
      renderBootChannelSelect();
      break;
    case State::Idle:
      renderIdle();
      break;
    case State::Menu:
      renderMenu();
      break;
    case State::IncomingWarning:
      renderIncoming();
      break;
    case State::Rename:
      renderRename();
      break;
    case State::SettingsMenu:
      renderSettingsMenu();
      break;
    case State::ToneMenu:
      renderToneMenu();
      break;
    case State::DisplayMenu:
      renderDisplayMenu();
      break;
    case State::SensitivityMenu:
      renderSensitivityMenu();
      break;
    case State::ChannelMenu:
      renderChannelMenu();
      break;
    case State::StatsScreen:
      renderStatsScreen();
      break;
    case State::RangeTest:
      renderRangeTest();
      break;
    case State::DismissPrompt:
      renderDismissPrompt();
      break;
    case State::Charging:
      renderCharging();
      break;
  }
  display.sendBuffer();
  lastRenderMs = millis();
}
} // namespace

void setBatteryStatusForDisplay(uint8_t percent, bool available, bool low) {
  batteryPercentForDisplay = percent;
  batteryAvailableForDisplay = available;
  // Rising edge of "low" is worth one interruption -- wake + a single short
  // beep. The latched hysteresis in Power::isLow() guarantees this doesn't
  // retrigger while the voltage bounces around the threshold.
  if (low && !batteryLowForDisplay) {
    wakeDisplay();
    beepPattern(1, BEEP_DURATION_MS);
  }
  batteryLowForDisplay = low;
}

void setChargingMode(bool charging, uint8_t percent, uint16_t millivolts, int16_t currentMa) {
  if (charging) {
    chargingPercentForDisplay = percent;
    chargingMillivoltsForDisplay = millivolts;
    chargingCurrentMaForDisplay = currentMa;
  }
  if (charging && state != State::Charging) {
    // Rising edge only -- wakeDisplay() gives the screen a fresh
    // CHARGING_SCREEN_TIMEOUT_MS window. Deliberately NOT called again on
    // every subsequent charging tick (main.cpp pushes fresh readings every
    // iteration): that would keep extending the window and the screen would
    // never honor its own 10 s auto-off while charging continued.
    state = State::Charging;
    stateEnteredMs = millis();
    // A warning repeat armed just before charging began must not fire once
    // charging ends: main.cpp suspends the radio for the whole charging
    // window, and the repeat would otherwise transmit stale/duplicate
    // content well after the fact. tick()'s pending-repeat check already
    // can't run while state == Charging (see tick()'s early return); this
    // also drops the now-moot retry outright rather than letting it fire on
    // the first post-charging tick.
    pendingRepeatArmed = false;
    wakeDisplay();
  } else if (!charging && state == State::Charging) {
    // Falling edge -- back to the rider's normal idle screen and display
    // timeout, called once by main.cpp right as charging ends.
    enterIdle();
    wakeDisplay();
  }
}

bool bootChannelPending() { return state == State::BootChannelSelect; }

void begin() {
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  // Active I2C presence check: U8g2's display.begin() ignores whether the panel
  // actually ACKs, so probe the address ourselves and log like Power::begin does
  // for the INA219 -- otherwise a missing/mis-soldered OLED boots silently.
  Wire.beginTransmission(OLED_I2C_ADDRESS);
  if (Wire.endTransmission() != 0) {
    Serial.println("Ui: OLED (SSD1306) not found on I2C -- display blank.");
  }
  display.begin();
  // Boot starts on the channel selection, not on Idle -- confirming (or the
  // 10 s auto-confirm) is what releases the first heartbeat, see main.cpp.
  state = State::BootChannelSelect;
  stateEnteredMs = millis();
  channelMenuValue = DeviceConfig::channel();
  // The firmware version doubles as the very first "event": visible on the
  // idle screen right after the channel is confirmed ("which version is your
  // device on?"), then naturally displaced by real events.
  showToast("FW " FIRMWARE_VERSION);
  wakeDisplay(); // boot always shows the startup screen for the first window
  render();
}

// One entry per State that auto-returns to Idle (or a state-specific action,
// see BootChannelSelect below) after a fixed duration with no interaction.
// Replaces what used to be a hand-written if-chain in tick(): CLAUDE.md
// warned that chain was a plain `if`-chain rather than a `switch`, so the
// compiler couldn't flag a State value that should time out but doesn't yet
// have an entry -- a table doesn't fix that (it's still just data), but it
// does mean a new timed state is one row here instead of a copy-pasted
// if-block easy to get subtly wrong (wrong variable, missed needsRender,
// ...), and there is exactly one place to scan instead of eleven scattered
// blocks. Idle/RangeTest/Charging are deliberately absent: Idle has nothing
// to time out of, RangeTest never times out by design (see its own comment
// in tick()), and Charging is handled by tick()'s own early return above
// this table (see that comment) -- none of the three could ever reach this
// loop with a real timeout to check anyway.
struct TimeoutEntry {
  State state;
  uint32_t timeoutMs;
  void (*onTimeout)(); // nullptr = the common case, enterIdle()
};
const TimeoutEntry kTimeouts[] = {
    // Unattended reboot (battery brownout mid-ride): auto-confirm whatever
    // channel is shown -- untouched, that is the persisted channel. The
    // countdown resets on every click, so a touched-but-abandoned selection
    // had 10 s on screen with "Start in Ns" before it wins.
    {State::BootChannelSelect, BOOT_CHANNEL_SELECT_TIMEOUT_MS, confirmBootChannel},
    {State::Menu, UI_MENU_TIMEOUT_MS, nullptr},
    {State::IncomingWarning, UI_INCOMING_DISPLAY_MS, nullptr},
    // Abandons the edit -- nothing is saved until the last position is confirmed.
    {State::Rename, UI_RENAME_TIMEOUT_MS, nullptr},
    {State::SettingsMenu, UI_MENU_TIMEOUT_MS, nullptr},
    // Abandons the change -- nothing is saved until confirmed with a long press.
    {State::ToneMenu, UI_RENAME_TIMEOUT_MS, nullptr},
    {State::DisplayMenu, UI_RENAME_TIMEOUT_MS, nullptr},
    {State::SensitivityMenu, UI_RENAME_TIMEOUT_MS, nullptr},
    {State::ChannelMenu, UI_RENAME_TIMEOUT_MS, nullptr},
    {State::StatsScreen, UI_MENU_TIMEOUT_MS, nullptr},
    // Keeps the rider -- the next reminder cycle will ask again. The prompt's
    // OTHER special behavior (refreshing the candidate every tick while it's
    // open) is intentionally not a timeout and stays as its own check further
    // down in tick(), not folded into this table.
    {State::DismissPrompt, UI_INCOMING_DISPLAY_MS, nullptr},
};

void tick() {
  uint32_t now = millis();

  // Charging gets an early return, deliberately NOT an entry in the if-chain
  // below (see the CLAUDE.md note that tick()'s chain is a plain if-chain the
  // compiler won't flag for a missing case): its own fixed sleep window
  // (CHARGING_SCREEN_TIMEOUT_MS, independent of DeviceConfig::displayTimeoutMs()
  // -- see wakeDisplay()) is the only thing left to do. Everything else below
  // (roster alerts, drop-off reminders, menu/edit timeouts, and the pending
  // warning-repeat retransmit) is moot -- the radio/roster themselves are
  // suspended by main.cpp for the whole time state == Charging, and the state
  // is only ever entered/left by setChargingMode(), never by a button gesture
  // or a timeout. The pending-repeat check in particular MUST stay below this
  // return: it calls Radio::send(), and main.cpp puts the radio to sleep
  // before ever calling Ui::tick() while charging -- see
  // setChargingMode()'s rising-edge handling, which also clears
  // pendingRepeatArmed so a repeat armed right before charging began doesn't
  // fire (on a still-sleeping radio) the instant charging ends either.
  if (state == State::Charging) {
    if (displayIsOn && static_cast<int32_t>(now - displayWakeUntilMs) >= 0) {
      sleepDisplay();
    }
    if (displayIsOn && now - lastRenderMs >= kRenderThrottleMs) {
      render();
    }
    return;
  }

  if (pendingRepeatArmed && static_cast<int32_t>(now - pendingRepeatDueMs) >= 0) {
    bool sent = Radio::send(pendingRepeatBuf, pendingRepeatLen);
    pendingRepeatArmed = false;
    if (pendingRepeatFirstFailed && sent) {
      // The retry got the warning out after all -- replace the failure toast.
      // Counts as the (one) sent warning now; the failed first copy never did.
      Stats::countWarningSent();
      char toast[24];
      snprintf(toast, sizeof(toast), "> %s", Protocol::warningLabel(pendingRepeatType));
      showToast(toast);
    }
  }

  bool needsRender = false;

  for (const TimeoutEntry &entry : kTimeouts) {
    if (state == entry.state && now - stateEnteredMs > entry.timeoutMs) {
      if (entry.onTimeout != nullptr) {
        entry.onTimeout();
      } else {
        enterIdle();
      }
      needsRender = true;
      break; // state (and stateEnteredMs) just changed -- no other entry can also match now
    }
  }

  if (state == State::DismissPrompt) {
    // Keep the prompt honest while it is open: refresh the candidate every
    // tick so the "weg seit" age stays live, a rider who came back mid-prompt
    // is replaced by the next-longest dropped one -- and if nobody is dropped
    // anymore, the prompt closes itself instead of showing a stale name.
    if (!Roster::longestDropped(dismissCandidate)) {
      enterIdle();
      needsRender = true;
    }
  }

  // A "falling back"/"dropped off" event is worth interrupting the rider for,
  // even if the display was asleep -- wake it exactly once per new such event.
  uint32_t alertGen = Roster::lastAlertGeneration();
  if (alertGen != lastSeenAlertGeneration) {
    lastSeenAlertGeneration = alertGen;
    wakeDisplay();
    if (Roster::lastAlertType() == Roster::AlertType::DroppedOff) {
      beepPattern(1, DROPPED_OFF_BEEP_DURATION_MS);
    } else {
      beepPattern(FALLING_BACK_BEEP_COUNT, BEEP_DURATION_MS);
    }
    needsRender = true;
  }

  // Periodic drop-off reminder while someone stays dropped off. Armed when the
  // first drop is noticed, disarmed (and the cycle counter reset) as soon as
  // everyone is back or removed. From the second cycle on, the beep comes
  // with the removal prompt -- but only over the idle screen; an open menu,
  // edit or incoming warning is never hijacked (the next cycle retries).
  if (!Roster::anyDroppedOff()) {
    dropReminderArmed = false;
    dropReminderCycles = 0;
  } else if (!dropReminderArmed) {
    dropReminderArmed = true;
    dropReminderCycles = 0;
    nextDropReminderMs = now + DROPPED_OFF_REMINDER_INTERVAL_MS;
  } else if (static_cast<int32_t>(now - nextDropReminderMs) >= 0) {
    nextDropReminderMs = now + DROPPED_OFF_REMINDER_INTERVAL_MS;
    dropReminderCycles++;
    beepPattern(1, BEEP_DURATION_MS);
    if (dropReminderCycles >= 2 && state == State::Idle) {
      wakeDisplay();
      enterDismissPrompt();
      needsRender = true;
    }
  }

  // RangeTest is exempt from display sleep (and has no timeout): a range walk
  // takes minutes of glancing at the live RSSI, and it only ever runs because
  // the rider explicitly started it -- exit is the long press. Timeout 0 =
  // "Nie": checked here (not via a far-future deadline, which would break the
  // signed-difference wraparound idiom for anything > 24.8 days out).
  if (displayIsOn && state != State::RangeTest && DeviceConfig::displayTimeoutMs() != 0 &&
      static_cast<int32_t>(now - displayWakeUntilMs) >= 0) {
    sleepDisplay();
  }

  if (displayIsOn && (needsRender || now - lastRenderMs >= kRenderThrottleMs)) {
    render();
  }
}

void onButtonClick() {
  // First press while asleep only wakes the display -- the rider can't see
  // what they're about to trigger otherwise (menu open / warning armed).
  if (!displayIsOn) {
    wakeDisplay();
    render();
    return;
  }
  wakeDisplay();

  switch (state) {
    case State::BootChannelSelect:
      channelMenuValue = (channelMenuValue + 1) % (GROUP_CHANNEL_MAX + 1);
      stateEnteredMs = millis(); // resets the auto-start countdown
      break;
    case State::Idle:
      enterMenu();
      break;
    case State::Menu:
      menuIndex = (menuIndex + 1) % kMenuItemCount;
      stateEnteredMs = millis(); // clicking counts as activity, resets the timeout
      break;
    case State::RangeTest: {
      int total = Roster::totalCount();
      rangeTestIndex = total > 0 ? (rangeTestIndex + 1) % total : 0;
      break;
    }
    case State::IncomingWarning:
      enterIdle(); // dismiss without acknowledging
      break;
    case State::DismissPrompt:
      enterIdle(); // keep the rider -- the next reminder cycle will ask again
      break;
    case State::Rename:
      renameAdvanceChar();
      break;
    case State::SettingsMenu:
      settingsIndex = (settingsIndex + 1) % kSettingsItemCount;
      stateEnteredMs = millis(); // clicking counts as activity, resets the timeout
      break;
    case State::ToneMenu:
      toneMenuFreq += BEEP_FREQUENCY_STEP_HZ;
      if (toneMenuFreq > BEEP_FREQUENCY_MAX_HZ) {
        toneMenuFreq = BEEP_FREQUENCY_MIN_HZ;
      }
      stateEnteredMs = millis(); // clicking counts as activity, resets the timeout
      tone(PIN_PIEZO, toneMenuFreq, BEEP_TEST_DURATION_MS);
      break;
    case State::DisplayMenu:
      displayMenuIndex = (displayMenuIndex + 1) % OLED_TIMEOUT_STEP_COUNT;
      stateEnteredMs = millis(); // clicking counts as activity, resets the timeout
      break;
    case State::SensitivityMenu:
      sensMenuLevel = (sensMenuLevel + 1) % (FALLING_BACK_SENSITIVITY_MAX + 1);
      stateEnteredMs = millis(); // clicking counts as activity, resets the timeout
      break;
    case State::ChannelMenu:
      channelMenuValue = (channelMenuValue + 1) % (GROUP_CHANNEL_MAX + 1);
      stateEnteredMs = millis(); // clicking counts as activity, resets the timeout
      break;
    case State::StatsScreen:
      stateEnteredMs = millis(); // nothing to cycle -- just keep the screen alive
      break;
    case State::Charging:
      // Nothing to cycle -- the wakeDisplay() above already gave the screen
      // a fresh 10 s window; that's the entire point of a click here.
      break;
  }
  render();
}

void onButtonLongPress() {
  // Same rule as onButtonClick(): a long press while asleep must not fire
  // blind (it can send a warning or open name-edit) -- swallow it as a wake.
  if (!displayIsOn) {
    wakeDisplay();
    render();
    return;
  }
  wakeDisplay();

  switch (state) {
    case State::BootChannelSelect:
      confirmBootChannel();
      break;
    case State::Idle:
      enterSettingsMenu();
      break;
    case State::Menu:
      sendWarning(kMenuItems[menuIndex]);
      enterIdle();
      break;
    case State::RangeTest:
      enterIdle(); // the only way out -- this mode has no timeout, see tick()
      break;
    case State::IncomingWarning:
      break; // dismissed with a short click only, by design -- see onButtonClick()
    case State::DismissPrompt: {
      char toast[24];
      if (Roster::dismiss(dismissCandidate.nodeId)) {
        snprintf(toast, sizeof(toast), "%s removed", dismissCandidate.nickname);
      } else {
        // Heartbeat came back between prompt and long press -- dismiss() was
        // a no-op, and claiming "removed" over a list that shows the rider
        // alive would be a lie.
        snprintf(toast, sizeof(toast), "%s is back", dismissCandidate.nickname);
      }
      showToast(toast);
      enterIdle();
      break;
    }
    case State::Rename:
      renameConfirmChar();
      break;
    case State::SettingsMenu:
      switch (settingsIndex) {
        case kSettingsItemMute:
          // Toggle in place -- staying in the menu shows the new state
          // immediately and allows toggling right back.
          muted = !muted;
          stateEnteredMs = millis();
          break;
        case kSettingsItemName:
          enterRename();
          break;
        case kSettingsItemTone:
          enterToneMenu();
          break;
        case kSettingsItemDisplay:
          enterDisplayMenu();
          break;
        case kSettingsItemSensitivity:
          enterSensitivityMenu();
          break;
        case kSettingsItemChannel:
          enterChannelMenu();
          break;
        case kSettingsItemStats:
          enterStatsScreen();
          break;
        case kSettingsItemTest:
          enterRangeTest();
          break;
        default: // kSettingsItemBack
          enterIdle();
          break;
      }
      break;
    case State::ToneMenu:
      DeviceConfig::setBeepFrequencyHz(toneMenuFreq);
      enterIdle();
      break;
    case State::DisplayMenu:
      DeviceConfig::setDisplayTimeoutMs(OLED_TIMEOUT_STEPS_MS[displayMenuIndex]);
      // The wakeDisplay() at the top of this handler still used the old
      // timeout -- re-arm so the just-chosen value applies immediately.
      wakeDisplay();
      enterIdle();
      break;
    case State::SensitivityMenu:
      DeviceConfig::setFallingBackSensitivity(sensMenuLevel);
      enterIdle();
      break;
    case State::ChannelMenu:
      commitChannel(channelMenuValue); // effective immediately, not just after reboot
      enterIdle();
      break;
    case State::StatsScreen:
      enterIdle();
      break;
    case State::Charging:
      // Nothing to confirm/commit -- the wakeDisplay() above already gave
      // the screen a fresh 10 s window, same as a short click.
      break;
  }
  render();
}

void onButtonDoubleClick() {
  if (state == State::BootChannelSelect) {
    // Booting is never the emergency moment -- treat this as a confirm
    // instead of firing an ATTENTION! onto a possibly-wrong group.
    wakeDisplay();
    confirmBootChannel();
    render();
    return;
  }
  if (state == State::Charging) {
    // The radio is suspended while charging (see main.cpp) -- silently
    // refuse the emergency gesture instead of pretending to send it. Just
    // extend the screen's wake window, like any other button press.
    wakeDisplay();
    render();
    return;
  }
  // No display-asleep swallow here, unlike click/long-press: this is the
  // "warn NOW, eyes stay on the road" path, and sending a generic ATTENTION!
  // blind is exactly its purpose. Whatever menu/edit was open is abandoned --
  // same priority call as an incoming warning taking over the screen.
  wakeDisplay();
  sendWarning(Protocol::WarningType::Attention);
  enterIdle();
  render();
}

void onIncomingWarning(const char *senderNickname, Protocol::WarningType type) {
  if (state == State::BootChannelSelect) {
    // The channel is not confirmed yet -- audible nudge, but don't let the
    // warning screen hijack (and thereby skip) the selection.
    beepPattern(WARNING_BEEP_COUNT, BEEP_DURATION_MS);
    return;
  }
  wakeDisplay(); // an incoming warning must be visible even if the display was asleep
  state = State::IncomingWarning;
  stateEnteredMs = millis();
  strncpy(incomingSenderNickname, senderNickname, sizeof(incomingSenderNickname) - 1);
  incomingSenderNickname[sizeof(incomingSenderNickname) - 1] = '\0';
  incomingType = type;
  beepPattern(WARNING_BEEP_COUNT, BEEP_DURATION_MS);
  render();
}

} // namespace Ui
