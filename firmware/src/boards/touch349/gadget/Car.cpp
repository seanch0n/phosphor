#ifdef BOARD_TOUCH349

#include "Car.h"
#include "Px.h"
#include "Radio.h"
#include "Settings.h"
#include "Vfd.h"
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

using namespace vfd;

// Alert colors stay the same in every theme: red means danger, amber means "look".
static constexpr uint16_t RED = px::rgb(255, 75, 62), RED_H = px::rgb(110, 28, 22);
static constexpr uint16_t AMBER = px::rgb(255, 181, 71), AMBER_H = px::rgb(96, 64, 22);
static constexpr uint16_t DARK = px::rgb(26, 5, 3), AMBER_OFF = px::rgb(48, 38, 16);

static constexpr int END = 100;               // width of each blind-spot end
static constexpr int MX0 = END + 4, MX1 = W - END - 4;  // the middle
static constexpr int MW = MX1 - MX0;

struct CarState {
  uint8_t bs[2] = { 0, 0 };      // blind spot left, right: 0 clear, 1 occupied, 2 occupied + signal toward it
  bool park = false;
  // The bumpers, seen from above with the car pointing up: front zones 0-3 then rear zones 4-7, each left to right
  // (corner, middle, middle, corner). NO_SENSOR where nothing is fitted, LOST for a sensor that stopped answering,
  // CLEAR for nothing in range, else cm.
  int zone[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
  uint32_t park_ms = 0;           // last time something was in range: parking ends 2 s after
  bool drowsy = false;
  bool lights_off = false;
  int signal_s = 0;               // seconds the turn signal has been on with no turn
  char signal_side = 'L';
  uint32_t moment_until = 0;
  uint32_t start_until = 0;
  float mpg = NAN, now_mpg = NAN, miles = NAN;
  int minutes = -1;
  float volts = NAN;
  uint32_t data_ms = 0;           // last time any car data arrived
};
static CarState cs;

static uint32_t next_beep_ms = 0;
static bool demo = false;
static int demo_scene = 0;
static uint32_t demo_ms = 0;
static constexpr int DEMO_SCENES = 7;
static constexpr uint32_t DEMO_STEP_MS = 4000;

static bool momentOn() { return cs.moment_until && (int32_t)(millis() - cs.moment_until) < 0; }
static bool startOn() { return cs.start_until && (int32_t)(millis() - cs.start_until) < 0; }
static bool remindersOn() { return cs.lights_off || cs.signal_s >= 20; }
static bool bsAlert() { return cs.bs[0] == 2 || cs.bs[1] == 2; }
static bool blink(uint32_t period = 500) { return (millis() / period) % 2 == 0; }

// ---------------------------------------------------------------------------------------------------------------------
// Demo: every screen with made-up numbers
// ---------------------------------------------------------------------------------------------------------------------

static void demoScene(int n)
{
  CarState s;
  s.mpg = 38.6f, s.now_mpg = 41, s.miles = 12.4f, s.minutes = 23, s.volts = 14.4f, s.data_ms = millis();
  switch (n) {
    case 0: s.start_until = millis() + 0x7fffffffUL; break;  // stays until the next tap
    case 1: break;                                     // cruising
    case 2: s.bs[0] = 2, s.bs[1] = 1; break;           // car on the left, signaling left; right occupied
    case 3: s.park = true, s.zone[4] = 140, s.zone[5] = 70, s.zone[6] = 30, s.zone[7] = 999; break;   // backing up
    case 4: s.drowsy = true; break;
    case 5: s.lights_off = true, s.signal_s = 34, s.signal_side = 'L'; break;
    case 6: s.moment_until = millis() + 0x7fffffffUL; break;
  }
  cs = s;
  next_beep_ms = 0;
  demo_scene = n;
  demo_ms = millis();
}

// ---------------------------------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------------------------------

static const char *const CHEVRON[] = { "....##", "...##.", "..##..", ".##...", "##....",
                                       ".##...", "..##..", "...##.", "....##" };

static void center(const char *s, int y, int p, const Ink &ink, int x0 = MX0, int x1 = MX1)
{
  text(s, x0 + (x1 - x0 - textWidth(s, p)) / 2, y, p, ink);
}

static void thickFrame(int x, int y, int w, int h, int t, uint16_t c)
{
  for (int i = 0; i < t; i++) frame(x + i, y + i, w - 2 * i, h - 2 * i, c);
}

static void drawEnd(int side)
{
  int x0 = side == 0 ? 0 : W - END;
  bool flip = side == 1;
  const char *label = side == 0 ? "L" : "R";
  switch (cs.bs[side]) {
    case 0:
      sprite(CHEVRON, 9, x0 + END / 2 - 12, 52, 4, GHOST, flip);
      center(label, 104, 3, GHOST_INK, x0, x0 + END);
      break;
    case 1:
      thickFrame(x0 + 14, 34, END - 28, END - 28, 3, AMBER);
      sprite(CHEVRON, 9, x0 + END / 2 - 12, 52, 4, AMBER, flip);
      center("NEAR", 118, 2, Ink{ AMBER }, x0, x0 + END);
      break;
    default:
      if (blink(250)) {
        rect(x0, 0, END, H, RED);
        sprite(CHEVRON, 9, x0 + END / 2 - (flip ? 4 : 20), 50, 4, DARK, flip);
        sprite(CHEVRON, 9, x0 + END / 2 - (flip ? 20 : 4), 50, 4, DARK, flip);
        center("CAR", 112, 3, Ink{ DARK }, x0, x0 + END);
      } else {
        thickFrame(x0 + 4, 4, END - 8, H - 8, 4, RED);
        center("CAR", 112, 3, Ink{ RED, RED_H }, x0, x0 + END);
      }
      break;
  }
}

static String fmt1(float v) { return isnan(v) ? String("--") : String(v, 1); }
static String fmt0(float v) { return isnan(v) ? String("--") : String((int)lroundf(v)); }

static void drawCruise(const DateTime &now)
{
  int h = now.hour;
  bool h24 = settings::h24();
  if (!h24) h = h % 12 == 0 ? 12 : h % 12;
  char t[6];
  snprintf(t, sizeof t, h < 10 ? " %d:%02d" : "%d:%02d", h, now.minute);
  seg(t, MX0 + 6, 22, 36, 78, 7, 7, LIT_INK);
  if (!h24) text(now.hour < 12 ? "AM" : "PM", MX0 + 14, 122, 2, DIM_INK);

  String mpg = fmt1(cs.mpg);
  int p = 6;
  text(mpg.c_str(), MX1 - 6 - textWidth(mpg.c_str(), p), 22, p, LIT_INK);
  const char *unit = "MPG TRIP";
  text(unit, MX1 - 6 - textWidth(unit, 2), 78, 2, DIM_INK);
  String row = "NOW " + fmt0(cs.now_mpg) + "  " + fmt1(cs.miles) + " MI  ";
  row += cs.minutes < 0 ? String("--") : String(cs.minutes / 60) + ":" + (cs.minutes % 60 < 10 ? "0" : "") + String(cs.minutes % 60);
  text(row.c_str(), MX1 - 6 - textWidth(row.c_str(), 2), 122, 2, DIM_INK);
}

static void drawStart()
{
  center("JETTA", 26, 7, LIT_INK);
  String line = isnan(cs.volts) ? String("-- V") : String(cs.volts, 1) + " V";
  line += millis() - cs.data_ms < 5000 ? "   CAR LINK OK" : "   WAITING FOR PI";
  center(line.c_str(), 112, 2, DIM_INK);
}

static void drawBlindSpot()
{
  const char *msg = cs.bs[0] == 2 ? "CAR ON LEFT" : "CAR ON RIGHT";
  center(msg, 50, 4, Ink{ RED, RED_H });
  center("CHECK YOUR MIRROR", 108, 2, DIM_INK);
}

static constexpr int PARK_RED = 35;  // where the bumper's LED strip flashes red: same here, and the only time it beeps
static constexpr int NO_SENSOR = -1, LOST = -2, CLEAR = 999;
static constexpr uint16_t GREEN = px::rgb(90, 225, 120), GREEN_H = px::rgb(26, 80, 40), LOST_C = px::rgb(40, 60, 130);
static uint16_t parkColor(int cm) { return cm < PARK_RED ? RED : cm < 80 ? AMBER : GREEN; }
static bool parkReading(int cm) { return cm >= 0 && cm < CLEAR; }
// Which band lights: 3 (nearest the car, red) under PARK_RED, 2 (amber) under 80 cm, 1 (outermost, green) under 150.
static int parkLevel(int cm) { return !parkReading(cm) || cm >= 150 ? 0 : cm < PARK_RED ? 3 : cm < 80 ? 2 : 1; }
static const char *const ZONE_NAME[8] = { "FRONT LEFT", "FRONT MID-L", "FRONT MID-R", "FRONT RIGHT",
                                          "REAR LEFT", "REAR MID-L", "REAR MID-R", "REAR RIGHT" };
static const char *const ZONE_CODE[8] = { "FL", "FML", "FMR", "FR", "RL", "RML", "RMR", "RR" };

static String parkText(int cm)
{
  int in = (int)lroundf(cm / 2.54f);
  if (in < 100) return String(in) + " IN";
  return String(in / 12) + " FT";
}

// The nearest sensor with something in range (under 150 cm), or -1: farther than that counts as clear.
static int nearestZone()
{
  int best = -1;
  for (int z = 0; z < 8; z++)
    if (parkLevel(cs.zone[z]) > 0 && (best < 0 || cs.zone[z] < cs.zone[best])) best = z;
  return best;
}

// The car from above, pointing up, with each bumper's zones in three bands around it, like the bumper sensor
// displays in newer cars. A band lights for the distance: far and green, then amber, then red and flashing.
static constexpr int CAR_X = W / 2, CAR_TOP = 48, CAR_BOTTOM = 124, CAR_HALF = 26;

static void drawCar()
{
  frame(CAR_X - CAR_HALF, CAR_TOP, CAR_HALF * 2, CAR_BOTTOM - CAR_TOP, DIM);
  frame(CAR_X - CAR_HALF + 1, CAR_TOP + 1, CAR_HALF * 2 - 2, CAR_BOTTOM - CAR_TOP - 2, GHOST);
  frame(CAR_X - 19, CAR_TOP + 14, 38, 12, DIM);        // windshield
  frame(CAR_X - 17, CAR_BOTTOM - 22, 34, 9, DIM);      // rear window
  rect(CAR_X - CAR_HALF - 5, CAR_TOP + 24, 5, 4, DIM);  // mirrors
  rect(CAR_X + CAR_HALF, CAR_TOP + 24, 5, 4, DIM);
}

static void drawZone(int z)
{
  int cm = cs.zone[z];
  if (cm == NO_SENSOR) return;
  static const int X0[4] = { -74, -37, 3, 40 }, WIDE = 34, TALL = 7;
  bool rear = z >= 4, corner = z % 4 == 0 || z % 4 == 3;
  int level = parkLevel(cm);
  bool flash_off = level == 3 && !blink(150);
  for (int band = 1; band <= 3; band++) {             // 1 outermost ... 3 nearest the car
    int gap = 4 + (3 - band) * 10;
    int y = rear ? CAR_BOTTOM + gap + (corner ? -9 : 0) : CAR_TOP - gap - TALL + (corner ? 9 : 0);   // corners curve in
    uint16_t c = cm == LOST ? LOST_C : band == level && !flash_off ? parkColor(cm) : GHOST;
    rect(CAR_X + X0[z % 4], y, WIDE, TALL, c);
  }
}

static void drawPark()
{
  drawCar();
  for (int z = 0; z < 8; z++) drawZone(z);
  // Left of the car: the nearest reading and where it is.
  int n = nearestZone();
  const int LX0 = MX0 + 4, LX1 = CAR_X - 80;
  if (n < 0) {
    center("CLEAR", 64, 4, Ink{ GREEN, GREEN_H }, LX0, LX1);
  } else {
    int cm = cs.zone[n];
    uint16_t c = parkColor(cm);
    center(ZONE_NAME[n], 34, 2, DIM_INK, LX0, LX1);
    String big = parkText(cm);
    center(big.c_str(), 64, 4, Ink{ c, c == GREEN ? GREEN_H : (c == RED ? RED_H : AMBER_H) }, LX0, LX1);
  }
  // Right of the car: every sensor.
  int y = 20, count = 0;
  for (int z = 0; z < 8; z++) if (cs.zone[z] != NO_SENSOR) count++;
  int step = count > 6 ? 17 : 22;
  y = max(10, (H - step * count) / 2);
  const int RX = CAR_X + 84;
  for (int z = 0; z < 8; z++) {
    int cm = cs.zone[z];
    if (cm == NO_SENSOR) continue;
    String line = String(ZONE_CODE[z]) + " " + (cm == LOST ? "LOST" : parkReading(cm) ? parkText(cm) : "CLEAR");
    text(line.c_str(), RX, y, 2, Ink{ cm == LOST ? LOST_C : parkReading(cm) && cm < 150 ? parkColor(cm) : DIM });
    y += step;
  }
}

static void drawDrowsy()
{
  bool on = blink(600);
  clear(on ? RED : DARK);
  Ink ink = on ? Ink{ DARK } : Ink{ RED, RED_H };
  text("WAKE UP", (W - textWidth("WAKE UP", 9)) / 2, 26, 9, ink);
  const char *sub = "EYES CLOSING - TAKE A BREAK";
  text(sub, (W - textWidth(sub, 2)) / 2, 122, 2, ink);
}

static void drawReminders()
{
  bool both = cs.lights_off && cs.signal_s >= 20;
  int y = both ? 34 : 64;
  if (cs.lights_off) {
    center("HEADLIGHTS OFF", y, 4, Ink{ AMBER, AMBER_H });
    y += 64;
  }
  if (cs.signal_s >= 20) {
    String s = String(cs.signal_side == 'R' ? "RIGHT" : "LEFT") + " SIGNAL ON " + String(cs.signal_s) + " S";
    center(s.c_str(), both ? y - 6 : y, both ? 2 : 3, Ink{ AMBER, both ? NONE : AMBER_H });
  }
}

// No data from the car yet (no Pi, no sensors): say so instead of a screen of dashes.
static bool idle() { return !demo && (!cs.data_ms || millis() - cs.data_ms > 15000); }

static void drawIdle()
{
  center("NO CAR DATA YET", 46, 3, LIT_INK);
  center("TAP FOR A DEMO", 104, 2, DIM_INK);
}

static void drawMoment()
{
  center("MOMENT SAVED", 48, 5, LIT_INK);
  center("LAST 30 S  -  ALL CAMERAS", 108, 2, DIM_INK);
}

void Car_Draw(const DateTime &now)
{
  if (cs.drowsy) {
    drawDrowsy();
    return;
  }
  clear();
  rect(END + 1, 12, 1, H - 24, GHOST);
  rect(W - END - 2, 12, 1, H - 24, GHOST);
  drawEnd(0);
  drawEnd(1);
  if (bsAlert()) drawBlindSpot();
  else if (cs.park) drawPark();
  else if (momentOn()) drawMoment();
  else if (remindersOn()) drawReminders();
  else if (startOn()) drawStart();
  else if (idle()) drawIdle();
  else drawCruise(now);
  if (demo) text("DEMO", W - END + 30, 4, 1, GHOST_INK);
}

static uint32_t taps = 0;

void Car_Tap(int, int)
{
  taps++;
  if (demo) {
    if (demo_scene + 1 < DEMO_SCENES) demoScene(demo_scene + 1);
    else demo = false, cs = CarState();  // past the last screen: back to "no car data"
  } else if (idle()) {
    demo = true;
    demoScene(0);
  }
}

uint32_t Car_FrameMs()
{
  if (cs.drowsy || bsAlert() || cs.park) return 100;
  return demo ? 250 : 500;
}

// ---------------------------------------------------------------------------------------------------------------------
// Alerts and beeps
// ---------------------------------------------------------------------------------------------------------------------

static bool was_start = false, was_bs = false, was_rem = false, was_moment = false;

static void beeps()
{
  bool st = startOn();
  if (st && !was_start) Radio_Beep(1046, 80, 2, 60);
  was_start = st;
  bool bs = bsAlert(), rem = remindersOn(), mom = momentOn();
  if (bs && !was_bs) Radio_Beep(1400, 90, 2, 70);
  if (rem && !was_rem) Radio_Beep(880, 160, 1);
  if (mom && !was_moment) Radio_Beep(1760, 60, 1);
  was_bs = bs, was_rem = rem, was_moment = mom;
  if ((int32_t)(millis() - next_beep_ms) < 0) return;
  if (cs.drowsy) {
    Radio_Beep(2000, 300, 3, 120);
    next_beep_ms = millis() + (demo ? 0x7fffffffUL : 1500);  // the demo plays it once
  } else if (cs.park) {
    int nz = nearestZone(), near = nz < 0 ? CLEAR : cs.zone[nz];
    if (near < PARK_RED) {  // quiet until it's red, then quick beeps, faster as it gets closer
      Radio_Beep(1200, 70, 1);
      next_beep_ms = millis() + (near < 25 ? 120 : 250);
    }
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// The bumper over ESP-NOW: the parking LED controller (vwreader/hardware/parking_leds) broadcasts both distances about
// 8 times a second, after its own blind-zone hold. Heard on whatever channel the board's WiFi is on.
// ---------------------------------------------------------------------------------------------------------------------

// Type 4: every sensor with where it sits. pos: high 4 bits the bumper (0 front, 1 rear), low 4 bits the zone
// 0-3 left to right; cm: distance, -1 nothing in range, -2 that sensor board isn't answering.
struct __attribute__((packed)) BumperHead {
  char magic[2];   // 'P','K'
  uint8_t version; // 1
  uint8_t type;    // 4
  uint8_t count;   // sensors that follow, up to 8
  uint16_t seq;
};
struct __attribute__((packed)) BumperSensor {
  uint8_t pos;
  int16_t cm;
};
static portMUX_TYPE bumper_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int16_t bumper_zone[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };  // as CarState.zone
static volatile uint32_t bumper_at = 0, bumper_rx = 0;
static uint32_t bumper_used = 0, manual_until = 0;   // zones= from the laptop win over the bumper this long
static bool espnow_on = false;

static void onBumper(const esp_now_recv_info_t *, const uint8_t *data, int len)
{
  if (len < (int)sizeof(BumperHead)) return;
  BumperHead h;
  memcpy(&h, data, sizeof h);
  if (h.magic[0] != 'P' || h.magic[1] != 'K' || h.version != 1 || h.type != 4 || h.count > 8 ||
      len != (int)(sizeof h + h.count * sizeof(BumperSensor)))
    return;
  int16_t z[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
  for (int i = 0; i < h.count; i++) {
    BumperSensor b;
    memcpy(&b, data + sizeof h + i * sizeof b, sizeof b);
    int bumper = b.pos >> 4, slot = b.pos & 15;
    if (bumper > 1 || slot > 3) continue;
    z[bumper * 4 + slot] = b.cm == -2 ? LOST : b.cm < 0 ? CLEAR : b.cm;
  }
  portENTER_CRITICAL(&bumper_mux);
  for (int i = 0; i < 8; i++) bumper_zone[i] = z[i];
  bumper_at = millis(), bumper_rx++;
  portEXIT_CRITICAL(&bumper_mux);
}

// Started once the WiFi radio is up. WiFi power saving is turned off: with it on the radio sleeps between the
// router's beacons and misses most messages.
static void bumperTick()
{
  if (!espnow_on && WiFi.getMode() != WIFI_OFF) {
    if (esp_now_init() == ESP_OK) {
      esp_now_register_recv_cb(onBumper);
      WiFi.setSleep(false);
      espnow_on = true;
      Serial.printf("bumper: listening on channel %d\n", WiFi.channel());
    }
  }
  int16_t z[8];
  uint32_t n;
  portENTER_CRITICAL(&bumper_mux);
  for (int i = 0; i < 8; i++) z[i] = bumper_zone[i];
  n = bumper_rx;
  portEXIT_CRITICAL(&bumper_mux);
  if (n == bumper_used || demo || (int32_t)(millis() - manual_until) < 0) return;   // nothing new, or not ours to show
  bumper_used = n;
  // The parking screen comes up while any sensor sees something in range, and then follows every sensor.
  bool near = false;
  for (int i = 0; i < 8; i++) near |= z[i] >= 0 && z[i] < 150;
  if (!near && !cs.park) return;
  for (int i = 0; i < 8; i++) cs.zone[i] = z[i];
  if (near) cs.park = true, cs.park_ms = millis();   // its own clock: bumper data isn't "car data" for the idle screen
}

bool Car_Tick()
{
  bumperTick();
  if (!demo && cs.park && millis() - cs.park_ms > 2000) cs.park = false;  // nothing in range for 2 s, or the bumper went quiet
  beeps();
  if (demo) return false;  // the demo never pulls the screen over
  return cs.drowsy || bsAlert() || cs.park || remindersOn() || momentOn();
}

// ---------------------------------------------------------------------------------------------------------------------
// HTTP /cmd name=car
// ---------------------------------------------------------------------------------------------------------------------

static String json()
{
  String j = "{\"demo\":" + String(demo ? "true" : "false") + ",\"scene\":" + String(demo_scene) + ",\"taps\":" + String(taps);
  j += ",\"bs\":[" + String(cs.bs[0]) + "," + String(cs.bs[1]) + "]";
  String zs;
  for (int i = 0; i < 8; i++) zs += (i ? "," : "") + String(cs.zone[i]);
  j += ",\"park\":" + String(cs.park ? "true" : "false") + ",\"zones\":[" + zs + "]";
  j += ",\"drowsy\":" + String(cs.drowsy ? "true" : "false");
  j += ",\"lights_off\":" + String(cs.lights_off ? "true" : "false");
  j += ",\"signal_s\":" + String(cs.signal_s);
  j += ",\"bumper\":{\"listening\":" + String(espnow_on ? "true" : "false") + ",\"channel\":" + String(WiFi.channel()) +
       ",\"heard\":" + String(bumper_rx) + ",\"age_ms\":" + String(bumper_at ? (long)(millis() - bumper_at) : -1L) +
       "}}";
  return j;
}

String Car_Command(const String &arg)
{
  int eq = arg.indexOf('=');
  String k = eq < 0 ? arg : arg.substring(0, eq), v = eq < 0 ? String() : arg.substring(eq + 1);
  if (k == "demo") {
    demo = true;
    demoScene(0);
    return json();
  }
  if (k == "stop") {
    demo = false;
    cs = CarState();
    return json();
  }
  if (k == "status") return json();
  demo = false;
  cs.data_ms = millis();
  if (k == "start") cs.start_until = millis() + 5000;
  else if (k == "bs") {  // L0..2,R0..2 in any order
    for (int i = 0; i + 1 < (int)v.length(); i++) {
      if (v[i] == 'L' || v[i] == 'R') cs.bs[v[i] == 'R'] = constrain(v[i + 1] - '0', 0, 2);
    }
  } else if (k == "park" || k == "zones") {  // park=off | zones=FL,FML,FMR,FR,RL,RML,RMR,RR (-1 none, -2 lost, 999 clear)
    manual_until = millis() + 3000;
    if (v == "off") cs.park = false;
    else {
      cs.park = true, cs.park_ms = millis();
      for (int i = 0, from = 0; i < 8; i++) {
        int c = v.indexOf(',', from);
        cs.zone[i] = from <= (int)v.length() && from >= 0 ? v.substring(from, c < 0 ? v.length() : c).toInt() : -1;
        if (c < 0) { for (int k2 = i + 1; k2 < 8; k2++) cs.zone[k2] = -1; break; }
        from = c + 1;
      }
    }
  } else if (k == "drowsy") cs.drowsy = v.toInt() != 0;
  else if (k == "lights") cs.lights_off = v.toInt() != 0;
  else if (k == "signal") {
    if (v.length() && (v[0] == 'L' || v[0] == 'R')) cs.signal_side = v[0], v = v.substring(1);
    cs.signal_s = v.toInt();
  } else if (k == "moment") cs.moment_until = millis() + 2500;
  else if (k == "trip") {
    float f[4] = { NAN, NAN, NAN, NAN };
    int n = 0, from = 0;
    while (n < 4 && from <= (int)v.length()) {
      int c = v.indexOf(',', from);
      if (c < 0) c = v.length();
      f[n++] = v.substring(from, c).toFloat();
      from = c + 1;
    }
    cs.mpg = f[0], cs.now_mpg = f[1], cs.miles = f[2], cs.minutes = isnan(f[3]) ? -1 : (int)f[3];
  } else if (k == "volts") cs.volts = v.toFloat();
  else return "{\"error\":\"demo|stop|start|bs=L0R0|zones=FL,FML,FMR,FR,RL,RML,RMR,RR|park=off|drowsy=1|lights=1|signal=L34|moment|trip=a,b,c,d|volts=v\"}";
  return json();
}

#endif
