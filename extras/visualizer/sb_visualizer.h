#pragma once
// Music visualizer for an ESPHome LVGL display: spectrum, Winamp-style bars, oscilloscope and a Geiss-like effect.
// Source: the microphone stream (48 kHz, 16 bit), fed via sbspec::feed() into a ring buffer (microphone task).
// sbspec::update() runs ~20x per second (main loop) and draws into its own RGB565 buffer in PSRAM,
// shown as an lv_image inside a container object (works without the LVGL canvas widget).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include "esp_heap_caps.h"
#include "lvgl.h"

namespace sbspec {

static constexpr int N = 1024;          // FFT length: 21 ms at 48 kHz, 47 Hz per bin
static constexpr int BANDS = 24;
static constexpr float F_LO = 100.0f;   // small speakers produce hardly anything below ~150 Hz
static constexpr float F_HI = 16000.0f;
static constexpr float RANGE_DB = 40.0f;
static constexpr int MODES = 4;
static const char *const MODE_NAMES[MODES] = {"SPECTRUM", "WINAMP", "OSCILLOSCOPE", "GEISS"};
static constexpr uint16_t BG = 0x0884;  // ~0x0B1220 (panel colour) in RGB565

static int16_t ring_[N];
static std::atomic<uint32_t> wpos_{0};

/// Call from the microphone data callback: 16-bit interleaved samples; only channel 0 is used.
inline void feed(const uint8_t *data, size_t len, uint8_t channels) {
  if (channels == 0) return;
  const int16_t *s = reinterpret_cast<const int16_t *>(data);
  const size_t frames = len / (2 * channels);
  uint32_t w = wpos_.load(std::memory_order_relaxed);
  for (size_t i = 0; i < frames; i++) ring_[(w++) & (N - 1)] = s[i * channels];
  wpos_.store(w, std::memory_order_release);
}

static inline uint16_t rgb(int r, int g, int b) {
  r = std::clamp(r, 0, 255); g = std::clamp(g, 0, 255); b = std::clamp(b, 0, 255);
  return (uint16_t) (((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static uint16_t hsv(float h, float s, float v) {
  h = h - floorf(h);
  const float i = floorf(h * 6.0f), f = h * 6.0f - i;
  const float p = v * (1 - s), q = v * (1 - f * s), t = v * (1 - (1 - f) * s);
  float r, g, b;
  switch ((int) i % 6) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
  }
  return rgb((int) (r * 255), (int) (g * 255), (int) (b * 255));
}

struct State {
  int W = 0, H = 0;
  uint16_t *fb = nullptr;  // W x H, RGB565
  lv_image_dsc_t dsc{};
  lv_obj_t *img = nullptr, *lbl = nullptr;
  int lbl_frames = 0, last_mode = -1;
  // analysis
  float win[N], re[N], im[N];
  int lo[BANDS], hi[BANDS];
  float lvl[BANDS] = {0}, val[BANDS] = {0}, peak[BANDS] = {0};
  int hold[BANDS] = {0};
  float top_db = -40.0f;
  uint32_t last_w = 0;
  int stale = 99;
  int16_t wave[N];
  float scope_amp = 2000.0f;
};
static State *st_ = nullptr;
static const char *offline_ = nullptr;  // message shown in the box during a network problem (nullptr = none)

/// Pass the network status; the text stays visible in the box as long as it is not nullptr.
/// Useful because without Home Assistant there is no music and the microphone stops, so the view goes flat.
inline void set_offline(const char *msg) { offline_ = msg; }

// Geiss: own low-resolution buffer per view (box: 2x2 blocks, full screen: 4x4 blocks)
struct Geiss {
  int GW = 0, GH = 0, scale = 2;
  float stretch = 1.0f;  // wide box: stretch shapes horizontally so they don't look flat
  uint8_t *g0 = nullptr, *g1 = nullptr;
  uint16_t *gmap[4] = {nullptr};
  uint16_t pal[256];
  int effect = 0, beat_cd = 0, beats = 0, frames_in_effect = 0;
  float hue = 0.55f, bass_avg = 0.0f, flash = 0.0f;
};
static Geiss *gbox_ = nullptr;

inline void fft_(float *re, float *im) {
  for (int i = 1, j = 0; i < N; i++) {
    int bit = N >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
  }
  for (int len = 2; len <= N; len <<= 1) {
    const float ang = -2.0f * (float) M_PI / len;
    const float wr = cosf(ang), wi = sinf(ang);
    for (int i = 0; i < N; i += len) {
      float cr = 1.0f, ci = 0.0f;
      for (int k = 0; k < len / 2; k++) {
        const int a = i + k, b = a + len / 2;
        const float tr = re[b] * cr - im[b] * ci, ti = re[b] * ci + im[b] * cr;
        re[b] = re[a] - tr; im[b] = im[a] - ti;
        re[a] += tr; im[a] += ti;
        const float n = cr * wr - ci * wi;
        ci = cr * wi + ci * wr;
        cr = n;
      }
    }
  }
}

inline void *ps_alloc_(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(n);
}

// Geiss warps: for each target pixel the source pixel (previous frame). 0 = zoom in + rotate, 1 = zoom out,
// 2 = swirl, 3 = wavy flow to the left.
inline void build_maps_(Geiss &s) {
  const float cx = (s.GW - 1) / 2.0f, cy = (s.GH - 1) / 2.0f;
  for (int m = 0; m < 4; m++) {
    for (int y = 0; y < s.GH; y++)
      for (int x = 0; x < s.GW; x++) {
        float dx = x - cx, dy = (y - cy) * s.stretch;  // work in 'square' coordinates
        float sx, sy;
        if (m == 0) {
          const float a = 0.035f, k = 0.955f;
          sx = (dx * cosf(a) - dy * sinf(a)) * k; sy = (dx * sinf(a) + dy * cosf(a)) * k;
        } else if (m == 1) {
          sx = dx * 1.03f; sy = dy * 1.06f;
        } else if (m == 2) {
          const float r = sqrtf(dx * dx + dy * dy) + 1.0f, a = 0.25f / sqrtf(r);
          sx = (dx * cosf(a) - dy * sinf(a)) * 0.98f; sy = (dx * sinf(a) + dy * cosf(a)) * 0.98f;
        } else {
          sx = dx + 2.0f; sy = dy + 3.0f * sinf(x * 0.06f);
        }
        const int ix = std::clamp((int) lroundf(cx + sx), 0, s.GW - 1);
        const int iy = std::clamp((int) lroundf(cy + sy / s.stretch), 0, s.GH - 1);
        s.gmap[m][y * s.GW + x] = (uint16_t) (iy * s.GW + ix);
      }
  }
}


inline bool geiss_init_(Geiss &g, int GW, int GH, int scale) {
  g.GW = GW; g.GH = GH; g.scale = scale;
  g.stretch = std::max(1.0f, ((float) GW / GH) / 2.2f);  // box 374x56 -> 3, full screen 200x120 -> 1
  g.g0 = (uint8_t *) ps_alloc_(GW * GH);
  g.g1 = (uint8_t *) ps_alloc_(GW * GH);
  for (auto &m : g.gmap) m = (uint16_t *) ps_alloc_(GW * GH * 2);
  if (!g.g0 || !g.g1 || !g.gmap[0] || !g.gmap[1] || !g.gmap[2] || !g.gmap[3]) return false;
  memset(g.g0, 0, GW * GH);
  memset(g.g1, 0, GW * GH);
  build_maps_(g);
  return true;
}

inline bool init_(lv_obj_t *box) {
  lv_obj_update_layout(box);
  const int W = lv_obj_get_content_width(box), H = lv_obj_get_content_height(box) & ~1;
  if (W < 32 || H < 16) return false;
  st_ = new State();
  State &s = *st_;
  s.W = W & ~1; s.H = H;
  s.fb = (uint16_t *) ps_alloc_(s.W * s.H * 2);
  if (!s.fb) return false;
  for (int i = 0; i < s.W * s.H; i++) s.fb[i] = BG;
  gbox_ = new Geiss();
  if (!geiss_init_(*gbox_, s.W / 2, s.H / 2, 2)) return false;
  for (int i = 0; i < N; i++) s.win[i] = 0.5f - 0.5f * cosf(2.0f * (float) M_PI * i / (N - 1));
  const float binhz = 48000.0f / N;
  int prev = 1;
  for (int b = 0; b < BANDS; b++) {
    const float f0 = F_LO * powf(F_HI / F_LO, (float) b / BANDS);
    const float f1 = F_LO * powf(F_HI / F_LO, (float) (b + 1) / BANDS);
    const int lo = std::max(prev, (int) lroundf(f0 / binhz));
    const int hi = std::max(lo + 1, (int) lroundf(f1 / binhz));
    s.lo[b] = lo; s.hi[b] = hi; prev = hi;
  }
  s.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  s.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  s.dsc.header.w = s.W;
  s.dsc.header.h = s.H;
  s.dsc.header.stride = s.W * 2;
  s.dsc.data_size = s.W * s.H * 2;
  s.dsc.data = (const uint8_t *) s.fb;
  s.img = lv_image_create(box);
  lv_image_set_src(s.img, &s.dsc);
  lv_obj_set_pos(s.img, 0, 0);
  lv_obj_set_clickable(s.img, false);
  s.lbl = lv_label_create(box);
  lv_obj_set_pos(s.lbl, 6, 4);
  lv_obj_set_style_text_color(s.lbl, lv_color_hex(0xCFE8FF), 0);
  lv_obj_set_clickable(s.lbl, false);
  lv_obj_set_hidden(s.lbl, true);
  return true;
}

// ---------------------------------------------------------------- analysis
inline void analyse_(State &s) {
  const uint32_t w = wpos_.load(std::memory_order_acquire);
  s.stale = (w != s.last_w) ? 0 : s.stale + 1;
  s.last_w = w;
  if (s.stale >= 3) {  // microphone not running
    for (auto &l : s.lvl) l = 0.0f;
    memset(s.wave, 0, sizeof(s.wave));
    return;
  }
  for (int i = 0; i < N; i++) {
    const int16_t v = ring_[(w + i) & (N - 1)];
    s.wave[i] = v;
    s.re[i] = v * s.win[i];
    s.im[i] = 0.0f;
  }
  fft_(s.re, s.im);
  const float ref = (N / 4.0f) * 32768.0f;  // full-scale sine with Hann window
  float db[BANDS], top = -120.0f;
  for (int b = 0; b < BANDS; b++) {
    float p = 0.0f;
    for (int k = s.lo[b]; k < s.hi[b] && k < N / 2; k++) p += s.re[k] * s.re[k] + s.im[k] * s.im[k];
    db[b] = 10.0f * log10f(p / (ref * ref) + 1e-12f);  // each band sums all its bins: music comes out roughly flat
    top = std::max(top, db[b]);
  }
  s.top_db = std::max({top, s.top_db - 0.05f, -45.0f});  // top follows the loudest band, decays ~1 dB/s
  for (int b = 0; b < BANDS; b++) s.lvl[b] = std::clamp((db[b] - (s.top_db - RANGE_DB)) / RANGE_DB, 0.0f, 1.0f);
}

inline void bars_dynamics_(State &s) {
  for (int b = 0; b < BANDS; b++) {
    s.val[b] = std::max(s.lvl[b], s.val[b] * 0.80f);
    if (s.val[b] >= s.peak[b]) { s.peak[b] = s.val[b]; s.hold[b] = 12; }
    else if (s.hold[b] > 0) s.hold[b]--;
    else s.peak[b] = std::max(0.0f, s.peak[b] - 0.015f);
  }
}

inline void fill_(State &s, int x0, int y0, int w, int h, uint16_t c) {
  x0 = std::max(0, x0); y0 = std::max(0, y0);
  const int x1 = std::min(s.W, x0 + w), y1 = std::min(s.H, y0 + h);
  for (int y = y0; y < y1; y++) {
    uint16_t *row = s.fb + y * s.W;
    for (int x = x0; x < x1; x++) row[x] = c;
  }
}

// ---------------------------------------------------------------- 0: spectrum
inline void draw_spectrum_(State &s) {
  bars_dynamics_(s);
  fill_(s, 0, 0, s.W, s.H, BG);
  const int gap = 4, bw = (s.W - gap * (BANDS - 1)) / BANDS;
  for (int b = 0; b < BANDS; b++) {
    const int x = b * (bw + gap);
    const int h = (int) lroundf(s.val[b] * (s.H - 4));
    for (int y = s.H - h; y < s.H; y++) {  // gradient cyan (top) -> blue (bottom)
      const float t = (float) y / s.H;
      fill_(s, x, y, bw, 1, rgb((int) (0x00 + t * 0x15), (int) (0xE5 - t * 0x80), (int) (0xFF - t * 0x3F)));
    }
    const int py = s.H - 3 - (int) lroundf(s.peak[b] * (s.H - 4));
    fill_(s, x, py, bw, 3, rgb(0xFF, 0xB3, 0x00));
  }
}

// ---------------------------------------------------------------- 1: Winamp
inline void draw_winamp_(State &s) {
  bars_dynamics_(s);
  fill_(s, 0, 0, s.W, s.H, rgb(0, 0, 0));
  const int seg = 5, segs = s.H / seg;  // 4 px blocks with 1 px gap
  const int gap = 3, bw = (s.W - gap * (BANDS - 1)) / BANDS;
  for (int b = 0; b < BANDS; b++) {
    const int x = b * (bw + gap);
    const int n = (int) lroundf(s.val[b] * segs);
    for (int i = 0; i < n; i++) {
      const float t = (float) i / (segs - 1);  // 0 = bottom (green), 1 = top (red)
      const uint16_t c = t < 0.5f ? rgb((int) (t * 2 * 255), 230, 0) : rgb(255, (int) ((1 - t) * 2 * 230), 0);
      fill_(s, x, s.H - (i + 1) * seg, bw, seg - 1, c);
    }
    const int pi = std::min(segs - 1, (int) lroundf(s.peak[b] * segs));
    if (pi > 0) fill_(s, x, s.H - (pi + 1) * seg + 2, bw, 2, rgb(200, 200, 200));
  }
}

// ---------------------------------------------------------------- 2: oscilloscope
inline void draw_scope_(State &s) {
  for (int i = 0; i < s.W * s.H; i++) {  // phosphor persistence: halve the previous frame
    const uint16_t c = s.fb[i];
    s.fb[i] = (c >> 1) & 0x7BEF;
  }
  const int cy = s.H / 2;
  fill_(s, 0, cy, s.W, 1, rgb(0x12, 0x31, 0x4A));
  int start = 0;  // trigger: first rising zero crossing for a stable picture
  for (int i = 1; i < N - s.W && i < 256; i++)
    if (s.wave[i - 1] < 0 && s.wave[i] >= 0) { start = i; break; }
  int pk = 0;
  for (int i = 0; i < s.W && start + i < N; i++) pk = std::max(pk, abs((int) s.wave[start + i]));
  s.scope_amp = std::max({(float) pk, s.scope_amp * 0.95f, 300.0f});
  const float k = (s.H / 2 - 3) / s.scope_amp;
  int prev = cy;
  for (int x = 0; x < s.W && start + x < N; x++) {
    const int y = std::clamp(cy - (int) lroundf(s.wave[start + x] * k), 0, s.H - 1);
    const int a = std::min(prev, y), b = std::max(prev, y);
    for (int yy = a; yy <= b; yy++) s.fb[yy * s.W + x] = rgb(0x40, 0xF0, 0xFF);
    prev = y;
  }
}

// ---------------------------------------------------------------- 3: Geiss
inline void line_g_(Geiss &s, int x0, int y0, int x1, int y1, uint8_t v) {
  const int dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  for (int n = 0; n < 2000; n++) {
    if (x0 >= 0 && x0 < s.GW && y0 >= 0 && y0 < s.GH) s.g1[y0 * s.GW + x0] = v;
    if (x0 == x1 && y0 == y1) break;
    const int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

inline void draw_geiss_(Geiss &s, const State &a, uint16_t *fb, int fbW) {
  // beat: bass (first bands) well above its running average
  float bass = 0.0f;
  for (int b = 0; b < 5; b++) bass += a.lvl[b];
  bass /= 5.0f;
  s.bass_avg = s.bass_avg * 0.95f + bass * 0.05f;
  if (s.beat_cd > 0) s.beat_cd--;
  const bool beat = s.beat_cd == 0 && bass > 0.35f && bass > s.bass_avg * 1.35f;
  if (beat) {
    s.beat_cd = 8;
    s.beats++;
    s.hue += 0.12f;
    s.flash = 1.0f;
  }
  if (++s.frames_in_effect > 300 || (beat && s.beats % 16 == 0)) {  // ~15 s or 16 beats: next warp
    s.effect = (s.effect + 1) % 4;
    s.frames_in_effect = 0;
  }
  s.hue += 0.0015f;
  s.flash *= 0.85f;

  // 1. warp the previous frame, blur slightly and fade
  const uint16_t *map = s.gmap[s.effect];
  const int GN = s.GW * s.GH;
  for (int i = 0; i < GN; i++) {
    const int src = map[i];
    const int r = (src % s.GW) < s.GW - 1 ? src + 1 : src;
    const int d = src + s.GW < GN ? src + s.GW : src;
    const int v = (2 * s.g0[src] + s.g0[r] + s.g0[d]) >> 2;
    s.g1[i] = (uint8_t) ((v * 245) >> 8);
  }
  // 2. draw the waveform on top (alternating line and circle)
  float pk = 300.0f;
  for (int i = 0; i < N; i++) pk = std::max(pk, (float) abs((int) a.wave[i]));
  const int bright = 200 + (int) (55 * s.flash);
  if ((s.beats / 8) % 2 == 0) {
    const int cy = s.GH / 2;
    int prev = cy;
    for (int x = 0; x < s.GW; x++) {
      const int y = std::clamp(cy - (int) lroundf(a.wave[x * N / s.GW] / pk * (s.GH / 2 - 2)), 0, s.GH - 1);
      for (int yy = std::min(prev, y); yy <= std::max(prev, y); yy++) s.g1[yy * s.GW + x] = (uint8_t) bright;
      prev = y;
    }
  } else {
    const float cx = s.GW / 2.0f, cy = s.GH / 2.0f;
    int px = -1, py = -1;
    for (int i = 0; i <= 180; i++) {  // closed 'circle' (ellipse) of line segments
      const float ang = i * 2.0f * (float) M_PI / 180.0f;
      const float r = (s.GH * 0.32f) * (1.0f + 0.7f * a.wave[((i % 180) * N / 180)] / pk);
      const int x = (int) lroundf(cx + cosf(ang) * r * s.stretch), y = (int) lroundf(cy + sinf(ang) * r);
      if (px >= 0) line_g_(s, px, py, x, y, (uint8_t) bright);
      px = x; py = y;
    }
  }
  std::swap(s.g0, s.g1);
  // 3. palette: hue drifts slowly, jumps on a beat; high values towards white
  for (int i = 0; i < 256; i++) {
    const float v = i / 255.0f;
    s.pal[i] = hsv(s.hue + v * 0.45f, 1.0f - v * v * v * 0.7f, std::min(1.0f, powf(v, 0.55f) * (1.0f + 0.4f * s.flash)));
  }
  // 4. upscale (scale x scale blocks) into the frame buffer
  const int k = s.scale;
  for (int y = 0; y < s.GH; y++) {
    const uint8_t *src = s.g0 + y * s.GW;
    uint16_t *row = fb + (k * y) * fbW;
    for (int x = 0; x < s.GW; x++) {
      const uint16_t c = s.pal[src[x]];
      for (int j = 0; j < k; j++) row[k * x + j] = c;
    }
    for (int j = 1; j < k; j++) memcpy(row + j * fbW, row, s.GW * k * 2);
  }
}

/// Call from an interval (~50 ms) while the page with the box is visible. mode: 0..3.
inline void update(lv_obj_t *box, int mode) {
  if (box == nullptr) return;
  if (st_ == nullptr && !init_(box)) return;
  State &s = *st_;
  mode = ((mode % MODES) + MODES) % MODES;
  if (mode != s.last_mode) {  // show the mode name for 1.5 s
    if (s.last_mode >= 0) {
      lv_label_set_text(s.lbl, MODE_NAMES[mode]);
      lv_obj_set_hidden(s.lbl, false);
      s.lbl_frames = 30;
    }
    if (mode == 2 || mode == 3) for (int i = 0; i < s.W * s.H; i++) s.fb[i] = 0;
    s.last_mode = mode;
  }
  if (offline_ != nullptr) {  // network problem: keep the message visible
    if (strcmp(lv_label_get_text(s.lbl), offline_) != 0) lv_label_set_text(s.lbl, offline_);
    lv_obj_set_hidden(s.lbl, false);
    s.lbl_frames = 1;  // hidden again one frame after recovery
  } else if (s.lbl_frames > 0 && --s.lbl_frames == 0) {
    lv_obj_set_hidden(s.lbl, true);
  }

  analyse_(s);
  switch (mode) {
    case 0: draw_spectrum_(s); break;
    case 1: draw_winamp_(s); break;
    case 2: draw_scope_(s); break;
    default: draw_geiss_(*gbox_, s, s.fb, s.W); break;
  }
  lv_obj_invalidate(s.img);
}

// ---------------------------------------------------------------- Geiss full screen
// Overlay on the LVGL top layer; a tap closes it. Rendered at 200 x 120, shown as 4 x 4 blocks.
struct Full {
  lv_obj_t *ov = nullptr, *img = nullptr, *hint = nullptr;
  uint16_t *fb = nullptr;
  int W = 0, H = 0, hint_frames = 0;
  lv_image_dsc_t dsc{};
  Geiss g;
  bool on = false;
};
static Full *fs_ = nullptr;

inline bool fullscreen_active() { return fs_ != nullptr && fs_->on; }

inline void fullscreen_close_cb_(lv_event_t *) {
  if (fs_ != nullptr && fs_->on) {
    fs_->on = false;
    lv_obj_set_hidden(fs_->ov, true);
  }
}

inline void fullscreen(bool on) {
  if (!on) { fullscreen_close_cb_(nullptr); return; }
  if (fs_ == nullptr) {
    Full *f = new Full();
    f->W = lv_display_get_horizontal_resolution(nullptr) & ~3;
    f->H = lv_display_get_vertical_resolution(nullptr) & ~3;
    f->fb = (uint16_t *) ps_alloc_(f->W * f->H * 2);
    if (f->fb == nullptr || !geiss_init_(f->g, f->W / 4, f->H / 4, 4)) return;
    memset(f->fb, 0, f->W * f->H * 2);
    f->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    f->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    f->dsc.header.w = f->W;
    f->dsc.header.h = f->H;
    f->dsc.header.stride = f->W * 2;
    f->dsc.data_size = f->W * f->H * 2;
    f->dsc.data = (const uint8_t *) f->fb;
    f->ov = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(f->ov);
    lv_obj_set_style_bg_opa(f->ov, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(f->ov, lv_color_hex(0x000000), 0);
    lv_obj_set_pos(f->ov, 0, 0);
    lv_obj_set_size(f->ov, lv_display_get_horizontal_resolution(nullptr), lv_display_get_vertical_resolution(nullptr));
    lv_obj_set_scrollable(f->ov, false);
    lv_obj_set_clickable(f->ov, true);
    lv_obj_add_event_cb(f->ov, fullscreen_close_cb_, LV_EVENT_CLICKED, nullptr);
    f->img = lv_image_create(f->ov);
    lv_image_set_src(f->img, &f->dsc);
    lv_obj_set_pos(f->img, 0, 0);
    lv_obj_set_clickable(f->img, false);
    f->hint = lv_label_create(f->ov);
    lv_label_set_text(f->hint, "tap to close");
    lv_obj_set_style_text_color(f->hint, lv_color_hex(0xCFE8FF), 0);
    lv_obj_set_pos(f->hint, 16, 12);
    lv_obj_set_clickable(f->hint, false);
    fs_ = f;
  }
  fs_->on = true;
  fs_->hint_frames = 40;
  lv_obj_set_hidden(fs_->hint, false);
  lv_obj_set_hidden(fs_->ov, false);
}

/// Call from the same interval while fullscreen_active() is true.
inline void update_full() {
  if (!fullscreen_active()) return;
  if (st_ == nullptr) return;  // the box view must have been initialised once
  analyse_(*st_);
  draw_geiss_(fs_->g, *st_, fs_->fb, fs_->W);
  if (fs_->hint_frames > 0 && --fs_->hint_frames == 0) lv_obj_set_hidden(fs_->hint, true);
  lv_obj_invalidate(fs_->img);
}

}  // namespace sbspec
