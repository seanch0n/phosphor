#ifdef BOARD_TOUCH349

#include "Ball.h"
#include <Preferences.h>
#include <sys/time.h>
#include <time.h>
#include "Motion.h"
#include "Px.h"
#include "Radio.h"
#include "Vfd.h"

using namespace vfd;

// The Times Square ball is raised at 6 PM Eastern on Dec 31 and drops during the last 60 seconds of the year.
// Midnight Eastern is 05:00 UTC (no daylight time in January), and the board's clock is NTP time, so the page
// counts to that instant directly; the board's own time zone setting doesn't matter.
static constexpr int64_t ET_OFFSET_S = 5 * 3600;
static constexpr int64_t DROP_MS = 60000;
static constexpr int64_t PARTY_MS = 10 * 60000;   // how long "happy new year" stays up
static constexpr int64_t TEST_PARTY_MS = 35000;   // the same, in a rehearsal (song + crackle)

static constexpr uint16_t WHITE = px::rgb(255, 255, 255), AMBER = px::rgb(255, 181, 71);
static constexpr uint16_t SKY = px::rgb(110, 190, 255), GOLD = px::rgb(255, 214, 90), RED = px::rgb(255, 80, 70);

// Wide layout: the pole on the left, words and numbers in the panel to its right (see Layout for the pole).
static constexpr int PANEL_X0 = 160, PANEL_X1 = 634, PANEL_CX = (PANEL_X0 + PANEL_X1) / 2;

static int64_t delay_ms = 0;     // TV lag: positive = the page runs this much behind real time
static int64_t test_shift = 0;   // rehearsal: added to the clock so midnight is a minute away
static bool testing = false;
static int64_t test_end = 0;     // real time (ms) the rehearsal is over
static bool prefs_loaded = false;

static int64_t nowMs()
{
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static int64_t daysFromCivil(int y, unsigned m, unsigned d)  // days since 1970-01-01
{
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

// The page's clock: real time, minus the TV delay, plus the rehearsal shift.
static int64_t pageMs() { return nowMs() - delay_ms + test_shift; }

// Midnight ET that the page is counting to (or just celebrated, for PARTY_MS after it).
static int64_t targetMs(int64_t t, int *year)
{
  time_t et = (time_t)((t - PARTY_MS) / 1000 - ET_OFFSET_S);
  struct tm g;
  gmtime_r(&et, &g);
  int y = g.tm_year + 1900 + 1;
  if (year) *year = y;
  return (daysFromCivil(y, 1, 1) * 86400 + ET_OFFSET_S) * 1000;
}

static bool timeValid() { return nowMs() > 1700000000000LL; }

static int64_t last_sec = INT64_MIN;  // whole seconds to midnight at the last frame (see sounds())

// The midnight song plays from its own task so the notes keep time whatever the screen is doing.
static volatile bool song_stop = false;
static TaskHandle_t song_task = nullptr;

static void stopTest()
{
  testing = false;
  test_shift = 0;
  last_sec = INT64_MIN;
  song_stop = true;
}

static void expireTest()
{
  if (testing && nowMs() >= test_end) stopTest();
}

// Real ms to the real midnight (TV delay included, rehearsal not).
static int64_t realRem()
{
  int64_t t = nowMs() - delay_ms;
  return targetMs(t, nullptr) - t;
}

// A rehearsal may start only well away from the real thing: it lasts 90 s, so it's over before the takeover.
static bool testAllowed() { return timeValid() && realRem() > 10 * 60000; }

static void loadPrefs()
{
  if (prefs_loaded) return;
  prefs_loaded = true;
  Preferences p;
  p.begin("ball", true);
  delay_ms = p.getInt("delay", 0);
  p.end();
}

// ---------------------------------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------------------------------

// The page draws into a "view": the wide screen, or the same buffer turned a quarter when the board stands on a short
// end (as the hourglass does). Everything draws through R(), so both layouts share the pieces.
static bool portrait = false, left_down = true;
static int VW = W, VH = H;
static char force = 'a';  // a = by the motion sensor, v = vertical (left edge down), w = wide (the "orient=" command)

static void R(int x, int y, int w, int h, uint16_t c)
{
  if (!portrait) {
    rect(x, y, w, h, c);
    return;
  }
  int x0 = max(0, x), y0 = max(0, y), x1 = min(VW, x + w), y1 = min(VH, y + h);
  if (x1 <= x0 || y1 <= y0) return;
  if (left_down) rect(W - y1, x0, y1 - y0, x1 - x0, c);
  else rect(y0, H - x1, y1 - y0, x1 - x0, c);
}

// Which way up: stood on a short end (the left or right edge down) is portrait; back on a long edge is wide. Lying flat
// keeps whatever it was.
static void orient()
{
  if (force != 'a') {
    portrait = force == 'v';
    left_down = true;
  } else if (Motion_Ok()) {
    float gx, gy, gz;
    Motion_Gravity(gx, gy, gz);
    if (fabsf(gx) > 0.6f) portrait = true, left_down = gx < 0;
    else if (fabsf(gy) > 0.6f) portrait = false;
  } else {
    portrait = false;
  }
  VW = portrait ? H : W;
  VH = portrait ? W : H;
}

// Dot-matrix text through R() (the theme's font, with its glow).
static void T(const char *s, int x, int y, int p, const Ink &ink)
{
  if (!portrait) {
    text(s, x, y, p, ink);
    return;
  }
  const Font &f = *style().font;
  for (int pass = 0; pass < 2; pass++) {
    if (pass == 0 && (ink.h == NONE || !style().glow)) continue;
    int cx = x;
    for (const char *q = s; *q; q++, cx += f.adv * p) {
      const uint8_t *rows = *q == ' ' ? nullptr : f.rows((uint8_t)*q);
      if (!rows) continue;
      for (int r = 0; r < f.h; r++)
        for (int c = 0; c < f.w; c++)
          if (rows[r] & (1 << (f.w - 1 - c))) {
            if (pass == 0) R(cx + c * p - 1, y + r * p - 1, p + 2, p + 2, ink.h);
            else R(cx + c * p, y + r * p, p, p, ink.c);
          }
    }
  }
}

// Seven-segment digits through R(), the same shapes as vfd::seg().
struct SegBox {
  int x, y, w, h;
};

static void segBoxes(int x, int y, int w, int h, int t, SegBox out[7])
{
  int hh = (h + 1) / 2, v = hh - t - (t + 1) / 2 - 2;
  out[0] = { x + t + 1, y, w - 2 * t - 2, t };
  out[1] = { x + w - t, y + t + 1, t, v };
  out[2] = { x + w - t, y + hh + (t + 1) / 2 + 1, t, v };
  out[3] = { x + t + 1, y + h - t, w - 2 * t - 2, t };
  out[4] = { x, y + hh + (t + 1) / 2 + 1, t, v };
  out[5] = { x, y + t + 1, t, v };
  out[6] = { x + t + 1, y + hh - t / 2, w - 2 * t - 2, t };
}

static void segShape(const SegBox &b, int grow, uint16_t color)
{
  bool horiz = b.w >= b.h;
  int t = horiz ? b.h : b.w;
  for (int k = -grow; k < t + grow; k++) {
    int kk = constrain(k, 0, t - 1);
    int inset = min(kk, t - 1 - kk) / 2 - grow;
    if (horiz) R(b.x + inset, b.y + k, b.w - 2 * inset, 1, color);
    else R(b.x + k, b.y + inset, 1, b.h - 2 * inset, color);
  }
}

static void S7(const char *s, int x, int y, int w, int h, int t, int gap, const Ink &ink)
{
  if (!portrait) {
    seg(s, x, y, w, h, t, gap, ink);
    return;
  }
  static const uint8_t DIGITS[] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };
  int cx = x;
  for (; *s; s++) {
    if (*s == ':') {
      int y1 = y + (h * 3 + 5) / 10, y2 = y + (h * 65 + 50) / 100;
      if (ink.h != NONE && style().glow) {
        R(cx - 2, y1 - 2, t + 4, t + 4, ink.h);
        R(cx - 2, y2 - 2, t + 4, t + 4, ink.h);
      }
      R(cx, y1, t, t, ink.c);
      R(cx, y2, t, t, ink.c);
      cx += t + gap;
      continue;
    }
    SegBox b[7];
    segBoxes(cx, y, w, h, t, b);
    uint8_t lit = *s >= '0' && *s <= '9' ? DIGITS[*s - '0'] : *s == '-' ? 0x40 : 0;
    for (int i = 0; i < 7; i++)
      if (!(lit & (1 << i)) && ink.ghost != NONE && style().ghosts) segShape(b[i], 0, ink.ghost);
    if (ink.h != NONE && style().glow)
      for (int i = 0; i < 7; i++)
        if (lit & (1 << i)) segShape(b[i], 2, ink.h);
    for (int i = 0; i < 7; i++)
      if (lit & (1 << i)) segShape(b[i], 0, ink.c);
    cx += w + gap;
  }
}

static int segWidth(const char *s, int w, int t, int gap)
{
  int x = 0;
  for (; *s; s++) x += (*s == ':' ? t : w) + gap;
  return x - gap;
}

static void centered(const char *s, int cx, int y, int p, const Ink &ink) { T(s, cx - textWidth(s, p) / 2, y, p, ink); }

static void segCentered(const char *s, int cx, int y, int w, int h, int t, int gap, const Ink &ink)
{
  S7(s, cx - segWidth(s, w, t, gap) / 2, y, w, h, t, gap, ink);
}

// Letters bouncing in a wave, each its own color.
static void bounceText(const char *msg, int cx, int y, int p, uint32_t ms, int phase)
{
  static const uint16_t COLORS[] = { LIT, GOLD, HOT, SKY };
  int x = cx - textWidth(msg, p) / 2;
  char one[2] = { 0, 0 };
  for (int i = 0; msg[i]; i++, x += 6 * p) {
    one[0] = msg[i];
    int dy = (int)(sinf(ms * 0.007f + (i + phase) * 0.7f) * 5);
    T(one, x, y + dy, p, Ink{ COLORS[(i + phase + ms / 300) % 4], NONE, NONE });
  }
}

static uint32_t hash3(int a, int b, int c)
{
  uint32_t h = (uint32_t)a * 73856093u ^ (uint32_t)b * 19349663u ^ (uint32_t)c * 83492791u;
  h ^= h >> 13;
  h *= 0x5bd1e995u;
  return h ^ (h >> 15);
}

static void disc(int cx, int cy, int r, uint16_t c)
{
  for (int dy = -r; dy <= r; dy++) {
    int half = (int)sqrtf((float)(r * r - dy * dy));
    R(cx - half, cy + dy, half * 2 + 1, 1, c);
  }
}

// Where the pole and ball go in each layout.
struct Layout {
  int pole_x, rod_top, ball_top, ball_bottom, r, year_y, year_p;
};
static const Layout LAND = { 76, 8, 30, 112, 20, 148, 2 };
static const Layout PORT = { 86, 46, 84, 372, 32, 418, 3 };

// The ball: a dot grid of crystal facets that twinkle.
static void drawBall(const Layout &L, int cy, bool lit, uint32_t ms)
{
  const int r = L.r, x0 = L.pole_x;
  if (lit) {
    disc(x0, cy, r + 4, HOTH);
    disc(x0, cy, r + 2, HALO);
  }
  disc(x0, cy, r, BG);
  const int step = 3;
  int frame = ms / 110;
  int fs = r * 9 / 20;  // facet size scales with the ball
  for (int gy = -r; gy <= r; gy += step) {
    for (int gx = -r; gx <= r; gx += step) {
      if (gx * gx + gy * gy > r * r) continue;
      uint16_t c;
      if (!lit) {
        c = GHOST;
      } else {
        // Facet color: a diamond pattern, with a highlight up and to the left.
        switch (((gx + 80) / fs + (gy + 80) / fs) % 4) {
          case 0: c = LIT; break;
          case 1: c = HOT; break;
          case 2: c = SKY; break;
          default: c = GOLD; break;
        }
        if (gx + gy < -r) c = WHITE;
        if (hash3(gx, gy, frame) % 11 == 0) c = WHITE;
        else if (hash3(gx, gy, frame + 7) % 9 == 0) c = DIM;
      }
      R(x0 + gx - 1, cy + gy - 1, 2, 2, c);
    }
  }
}

static void drawPole(const Layout &L, int ball_y, bool lit, int year, bool year_lit, uint32_t ms)
{
  R(L.pole_x - 2, L.rod_top, 4, L.ball_bottom + L.r - L.rod_top, DIM);
  R(L.pole_x - 8, L.rod_top - 2, 16, 3, DIM);
  drawBall(L, ball_y, lit, ms);
  if (year <= 0) return;  // no time yet
  char ys[8];
  snprintf(ys, sizeof(ys), "%d", year);
  bool blink = year_lit && (ms / 300) % 2;
  Ink ink = year_lit ? Ink{ blink ? WHITE : HOT, HOTH, NONE } : Ink{ GHOST, NONE, NONE };
  centered(ys, L.pole_x, L.year_y, L.year_p, ink);
}

// ---------------------------------------------------------------------------------------------------------------------
// Fireworks
// ---------------------------------------------------------------------------------------------------------------------

struct Spark {
  float x, y, vx, vy;
  uint16_t c;
  uint8_t life;  // frames left
};
static constexpr int MAX_SPARKS = 320;
static Spark sparks[MAX_SPARKS];
static uint32_t next_burst_ms = 0;

static void burst(uint32_t seed)
{
  static const uint16_t COLORS[] = { 0, 0, AMBER, SKY, GOLD, RED, WHITE };
  uint16_t c = COLORS[seed % 7];
  if (c == 0) c = (seed & 8) ? HOT : LIT;
  float x = 20 + (seed >> 4) % (VW - 40), y = 20 + (seed >> 12) % (portrait ? 330 : 70);
  int made = 0;
  for (int i = 0; i < MAX_SPARKS && made < 26; i++) {
    if (sparks[i].life) continue;
    float a = made * (6.2832f / 26) + (seed % 100) * 0.01f;
    float v = 2.2f + ((seed >> (made % 20)) & 3) * 0.35f;
    sparks[i] = { x, y, cosf(a) * v, sinf(a) * v * 0.8f, c, (uint8_t)(22 + made % 6) };
    made++;
  }
}

static void drawFireworks(uint32_t ms, int64_t since)  // since: ms after midnight
{
  if ((int32_t)(ms - next_burst_ms) >= 0) {
    burst(hash3(ms, ms >> 7, 99));
    next_burst_ms = ms + (since < 30000 ? 110 + hash3(ms, 3, 5) % 200 : 250 + hash3(ms, 3, 5) % 450);
  }
  for (auto &s : sparks) {
    if (!s.life) continue;
    s.x += s.vx;
    s.y += s.vy;
    s.vx *= 0.95f;
    s.vy = s.vy * 0.95f + 0.09f;
    s.life--;
    uint16_t c = s.life > 10 ? s.c : s.life > 4 ? DIM : GHOST;
    int sz = s.life > 14 ? 3 : 2;
    if (s.x >= 0 && s.x < VW && s.y >= 0 && s.y < VH) R((int)s.x, (int)s.y, sz, sz, c);
  }
}

// Confetti: falls across the whole screen for the first 90 s.
struct Confetti {
  float x, y, vy, ph;
  uint16_t c;
};
static constexpr int N_CONFETTI = 80;
static Confetti confetti[N_CONFETTI];
static bool confetti_ready = false;

static void drawConfetti(uint32_t ms, int64_t since)
{
  static const uint16_t COLORS[] = { HOT, LIT, GOLD, SKY, WHITE, AMBER, RED };
  if (!confetti_ready) {
    for (int i = 0; i < N_CONFETTI; i++) {
      uint32_t r = hash3(i, 17, ms);
      confetti[i] = { (float)(r % VW), -(float)((r >> 10) % VH), 0.6f + ((r >> 20) % 100) * 0.012f,
                      (float)(r % 628) * 0.01f, COLORS[(r >> 7) % 7] };
      if (portrait) confetti[i].vy *= 2.5f;  // a taller screen: fall faster to fill it
    }
    confetti_ready = true;
  }
  if (since > 90000) return;
  for (auto &p : confetti) {
    p.y += p.vy;
    p.x += sinf(p.ph + ms * 0.004f) * 0.7f;
    if (p.y > VH && since < 80000) p.y -= VH + 6, p.x = (float)(hash3((int)p.x, (int)ms, 5) % VW);
    bool flat = sinf(p.ph * 3 + ms * 0.01f) > 0;  // tumbling: wide, then edge-on
    if (p.y >= 0 && p.y < VH) R((int)p.x, (int)p.y, flat ? 3 : 1, flat ? 2 : 3, p.c);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// Sound
// ---------------------------------------------------------------------------------------------------------------------

// Notes in Hz (0 = rest) and lengths in ms.
enum : int16_t { N_D5 = 587, N_E5 = 659, N_G5 = 784, N_A5 = 880, N_B5 = 988, N_C6 = 1047, N_D6 = 1175, N_E6 = 1319, N_FS6 = 1480,
                 N_G6 = 1568, N_A6 = 1760, N_C7 = 2093, N_D7 = 2349 };
struct Note {
  int16_t hz, ms;
};
static constexpr int Q = 460, DQ = Q * 3 / 4, S = Q / 4;  // quarter, dotted eighth, sixteenth
static const Note SONG[] = {
  // Fanfare: two rising calls, the second a step higher, then a held chord tone.
  { N_C6, 120 }, { 0, 40 }, { N_E6, 120 }, { 0, 40 }, { N_G6, 120 }, { 0, 40 }, { N_C7, 650 }, { 0, 250 },
  { N_D6, 120 }, { 0, 40 }, { N_FS6, 120 }, { 0, 40 }, { N_A6, 120 }, { 0, 40 }, { N_D7, 900 }, { 0, 500 },
  { N_G6, 90 }, { N_G6, 90 }, { N_G6, 90 }, { N_C7, 1100 }, { 0, 700 },
  // Auld Lang Syne, first verse (traditional), in G.
  { N_D5, Q },
  { N_G5, DQ }, { N_G5, S }, { N_G5, Q }, { N_B5, Q },
  { N_A5, DQ }, { N_G5, S }, { N_A5, Q }, { N_B5, Q },
  { N_G5, DQ }, { N_G5, S }, { N_B5, Q }, { N_D6, Q },
  { N_E6, Q * 3 }, { N_E6, Q },
  { N_D6, DQ }, { N_B5, S }, { N_B5, Q }, { N_G5, Q },
  { N_A5, DQ }, { N_G5, S }, { N_A5, Q }, { N_B5, Q },
  { N_G5, DQ }, { N_E5, S }, { N_E5, Q }, { N_D5, Q },
  { N_G5, Q * 3 }, { 0, 600 },
};

// Chimes at 5 and 2 minutes to go: three rising notes, then four (one higher) at 2 minutes.
static const Note CHIME5[] = { { N_C6, 380 }, { N_E6, 380 }, { N_G6, 900 } };
static const Note CHIME2[] = { { N_C6, 300 }, { N_E6, 300 }, { N_G6, 300 }, { N_C7, 1000 } };

struct Tune {
  const Note *notes;
  int n;
  bool crackle;
};
static const Tune TUNE_SONG = { SONG, (int)(sizeof(SONG) / sizeof(SONG[0])), true };
static const Tune TUNE_5 = { CHIME5, 3, false };
static const Tune TUNE_2 = { CHIME2, 4, false };

static void songTask(void *arg)
{
  const Tune *tune = (const Tune *)arg;
  for (int i = 0; i < tune->n; i++) {
    const Note &n = tune->notes[i];
    if (song_stop) break;
    if (n.hz) Radio_Beep(n.hz, max(20, n.ms - 35));  // a short gap so repeated notes are heard as two
    vTaskDelay(pdMS_TO_TICKS(n.ms));
  }
  // Then crackle, like the fireworks: short low pops, thinning out over 10 s.
  uint32_t t0 = millis();
  while (tune->crackle && !song_stop && millis() - t0 < 10000) {
    uint32_t r = esp_random();
    Radio_Beep(110 + r % 260, 10 + (r >> 9) % 22);
    vTaskDelay(pdMS_TO_TICKS(50 + (r >> 16) % 120 + (millis() - t0) / 40));
  }
  song_task = nullptr;
  vTaskDelete(nullptr);
}

static void playTune(const Tune &tune)
{
  if (song_task) return;
  song_stop = false;
  xTaskCreate(songTask, "ballsong", 3072, (void *)&tune, 2, &song_task);
}

static void startSong() { playTune(TUNE_SONG); }

// The 5- and 2-minute chimes follow the real clock (with the TV delay), on any page; a rehearsal doesn't play them.
static void chimeTick()
{
  static int64_t last = INT64_MIN;
  int64_t rem = realRem();
  int64_t sec = rem > 0 ? (rem + 999) / 1000 : 0;
  if (sec != last) {
    if (last != INT64_MIN && last - sec == 1) {
      if (sec == 300) playTune(TUNE_5);
      else if (sec == 120) playTune(TUNE_2);
    }
    last = sec;
  }
}

static void sounds(int64_t rem)
{
  int64_t sec = rem > 0 ? (rem + 999) / 1000 : -((-rem) / 1000);  // seconds left, rounded up: ... 2, 1, 0 at midnight, -1 ...
  if (sec != last_sec) {
    bool fresh = last_sec != INT64_MIN && last_sec - sec == 1;  // one tick, not a jump (page opened, test started)
    if (fresh) {
      if (sec == 60) Radio_Beep(1320, 90, 2, 90);       // the drop starts
      else if (sec >= 1 && sec <= 10) Radio_Beep(sec <= 3 ? 1175 : 880, 140);
      else if (sec == 0) startSong();                    // midnight
    }
    last_sec = sec;
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------------------------------------------------

void Ball_Draw()
{
  loadPrefs();
  expireTest();
  orient();
  static bool was_portrait = false;
  if (portrait != was_portrait) {  // turned: start the particles over in the new shape
    was_portrait = portrait;
    confetti_ready = false;
    for (auto &sp : sparks) sp.life = 0;
  }
  clear();
  uint32_t ms = millis();
  const Layout &L = portrait ? PORT : LAND;
  const int cx = portrait ? VW / 2 : PANEL_CX;  // the middle of the words and numbers
  if (!timeValid()) {
    drawPole(L, L.ball_bottom, false, 0, false, ms);
    if (portrait) {
      centered("WAITING", cx, 460, 3, LIT_INK);
      centered("FOR THE TIME", cx, 500, 2, LIT_INK);
      centered("NEEDS WIFI", cx, 530, 2, DIM_INK);
    } else {
      centered("WAITING FOR THE TIME", cx, 60, 3, LIT_INK);
      centered("NEEDS WIFI", cx, 100, 2, DIM_INK);
    }
    return;
  }

  int year;
  int64_t t = pageMs();
  int64_t target = targetMs(t, &year);
  int64_t rem = target - t;  // ms to midnight ET; negative while celebrating
  sounds(rem);

  // Where the ball is (per mille of the way down): down until it's raised at 6 PM ET on Dec 31, up, then down over
  // the last minute.
  int down = 0;
  bool lit = true;
  int64_t raise = target - 6LL * 3600 * 1000;
  if (rem > 0 && t < raise) down = 1000, lit = false;
  else if (rem > 0 && t < raise + 60000) down = 1000 - (int)((t - raise) * 1000 / 60000);
  else if (rem > 0 && rem <= DROP_MS) down = 1000 - (int)(rem * 1000 / DROP_MS);
  else if (rem <= 0) down = 1000;
  int ball_y = L.ball_top + (L.ball_bottom - L.ball_top) * down / 1000;

  char ys[8];
  snprintf(ys, sizeof(ys), "%d", year);
  if (rem > 0) confetti_ready = false;  // fresh confetti for the next midnight (or rehearsal)

  if (rem <= 0 && -rem < 1400) {
    // Zero: the whole screen strobes, the new year cut out of it.
    int64_t since = -rem;
    bool on = (since / 140) % 2 == 0;
    R(0, 0, VW, VH, on ? WHITE : HOT);
    Ink cut = { BG, NONE, NONE };
    if (portrait) {
      char a[3] = { ys[0], ys[1], 0 }, b[3] = { ys[2], ys[3], 0 };
      segCentered(a, cx, 160, 70, 140, 14, 16, cut);
      segCentered(b, cx, 340, 70, 140, 14, 16, cut);
    } else {
      segCentered(ys, W / 2, 14, 84, 144, 16, 22, cut);
    }
  } else if (rem <= 0) {
    // Happy new year.
    int64_t since = -rem;
    drawFireworks(ms, since);
    drawConfetti(ms, since);
    drawPole(L, ball_y, true, portrait ? 0 : year, true, ms);  // vertical: the big year below is enough
    bool pulse = since < 15000 && (ms / 250) % 2;
    Ink big = pulse ? Ink{ WHITE, HOTH, NONE } : HOT_INK;
    Ink steady = (ms / 400) % 2 ? LIT_INK : Ink{ GOLD, NONE, NONE };
    if (portrait) {
      segCentered(ys, cx, 424, 34, 72, 7, 8, big);
      if (since < 60000) {
        bounceText("HAPPY", cx, 530, 3, ms, 0);
        bounceText("NEW YEAR", cx, 572, 3, ms, 6);
      } else {
        centered("HAPPY", cx, 530, 3, steady);
        centered("NEW YEAR", cx, 572, 3, steady);
      }
    } else {
      segCentered(ys, cx, 12, 58, 100, 12, 14, big);
      if (since < 60000) bounceText("HAPPY NEW YEAR", cx, 128, 3, ms, 0);
      else centered("HAPPY NEW YEAR", cx, 130, 3, steady);
    }
  } else if (rem <= 10000) {
    // The last ten: one huge digit.
    drawPole(L, ball_y, true, year, false, ms);
    char d[4];
    snprintf(d, sizeof(d), "%d", (int)((rem + 999) / 1000));
    Ink ink = rem % 1000 > 700 ? Ink{ WHITE, HOTH, NONE } : HOT_INK;  // flashes bright at the top of each second
    if (portrait) segCentered(d, cx, 450, 72, 168, 14, 10, ink);
    else segCentered(d, cx, 8, 86, 156, 16, 20, ink);
  } else if (rem <= DROP_MS) {
    drawPole(L, ball_y, true, year, false, ms);
    char sec[4];
    snprintf(sec, sizeof(sec), "%d", (int)((rem + 999) / 1000));
    if (portrait) {
      centered("DROPPING", cx, 12, 2, HOT_INK);
      segCentered(sec, cx, 456, 56, 112, 11, 12, LIT_INK);
      centered("SECONDS", cx, 590, 2, DIM_INK);
    } else {
      centered("THE BALL IS DROPPING", cx, 8, 2, HOT_INK);
      segCentered(sec, cx, 34, 62, 116, 12, 16, LIT_INK);
    }
  } else {
    drawPole(L, ball_y, lit, year, false, ms);
    int64_t s = (rem + 999) / 1000;
    int days = s / 86400, h = s / 3600 % 24, m = s / 60 % 60, sec = s % 60;
    char buf[20];
    if (portrait) {
      centered("TIMES SQUARE", cx, 12, 2, DIM_INK);
      if (days > 0) {
        snprintf(buf, sizeof(buf), days == 1 ? "%d DAY" : "%d DAYS", days);
        centered(buf, cx, 456, 3, LIT_INK);
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, sec);
        segCentered(buf, cx, 492, 18, 38, 4, 4, LIT_INK);
      } else {
        snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, sec);
        segCentered(buf, cx, 462, 22, 52, 5, 4, LIT_INK);
      }
      if (!lit && days == 0) {
        centered("BALL GOES UP", cx, 552, 2, DIM_INK);
        centered("AT 6 PM ET", cx, 574, 2, DIM_INK);
      } else {
        centered("TO MIDNIGHT", cx, 552, 2, DIM_INK);
        centered("EASTERN", cx, 574, 2, DIM_INK);
      }
    } else {
      centered("TIMES SQUARE BALL DROP", cx, 8, 2, DIM_INK);
      if (days > 0) {
        snprintf(buf, sizeof(buf), "%d:%02d:%02d:%02d", days, h, m, sec);
        segCentered(buf, cx, 38, 34, 76, 7, 8, LIT_INK);
      } else {
        snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, sec);
        segCentered(buf, cx, 34, 46, 88, 8, 11, LIT_INK);
      }
      const char *sub = days > 0 ? "DAYS : HRS : MIN : SEC TO MIDNIGHT ET" : !lit ? "BALL GOES UP AT 6 PM ET" : "TO MIDNIGHT ET";
      centered(sub, cx, 140, 2, DIM_INK);
    }
  }

  const char *foot = nullptr;
  char b[24];
  Ink fink = DIM_INK;
  if (testing) foot = "REHEARSAL - TAP TO STOP";
  else if (delay_ms) snprintf(b, sizeof(b), "TV DELAY %+.1fS", delay_ms / 1000.0), foot = b, fink = GHOST_INK;
  if (foot) {
    if (portrait) centered(foot, cx, VH - 10, 1, fink);
    else T(foot, PANEL_X0, H - 9, 1, fink);
  }
}

static void startTest()
{
  if (!testAllowed()) return;
  test_shift = realRem() - 65000;  // midnight in 65 s
  test_end = nowMs() + 65000 + TEST_PARTY_MS;
  testing = true;
  last_sec = INT64_MIN;
}

void Ball_Tap(int, int)
{
  if (testing) {
    stopTest();
    return;
  }
  // Within 10 minutes of the real thing (and during the party) a tap does nothing, so a bump can't spoil it.
  startTest();
}

uint32_t Ball_FrameMs()
{
  expireTest();
  if (!timeValid()) return 1000;
  int64_t t = pageMs();
  int64_t rem = targetMs(t, nullptr) - t;
  if (rem <= 0) return 40;              // fireworks
  if (rem <= DROP_MS + 2000) return 40;  // the drop
  return 100;
}

bool Ball_Wants()
{
  expireTest();
  if (!timeValid()) return false;
  loadPrefs();
  chimeTick();
  int64_t rem = realRem();
  return rem <= 70000 && rem > -120000;
}

String Ball_Command(const String &arg)
{
  // delay=7.5  TV lag in seconds (saved) | test | stop | status
  if (arg.startsWith("delay=")) {
    delay_ms = (int64_t)(arg.substring(6).toFloat() * 1000);
    Preferences p;
    p.begin("ball", false);
    p.putInt("delay", (int)delay_ms);
    p.end();
    prefs_loaded = true;
    last_sec = INT64_MIN;
  } else if (arg == "test") {
    startTest();  // refused within 10 minutes of midnight
  } else if (arg.startsWith("orient=")) {  // auto | vertical | wide
    force = arg.length() > 7 ? arg[7] : 'a';
    if (force != 'v' && force != 'w') force = 'a', portrait = false;  // back to the sensor, from wide (flat keeps it)
  } else if (arg == "chime5") {
    playTune(TUNE_5);
  } else if (arg == "chime2") {
    playTune(TUNE_2);
  } else if (arg == "stop") {
    stopTest();
  }
  loadPrefs();
  int year;
  int64_t t = pageMs();
  int64_t rem = targetMs(t, &year) - t;
  char b[200];
  snprintf(b, sizeof(b), "{\"year\":%d,\"ms_to_midnight_et\":%lld,\"delay_ms\":%lld,\"test\":%s,\"time_ok\":%s,\"vertical\":%s}\n", year,
           (long long)rem, (long long)delay_ms, testing ? "true" : "false", timeValid() ? "true" : "false",
           portrait ? "true" : "false");
  return String(b);
}

#endif
