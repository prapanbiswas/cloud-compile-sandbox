// =============================================================================
// LED Engine firmware 1.1.0 - ESP32 DevKit, Arduino framework, single file.
// Renders effect JSON on addressable LEDs. Wi-Fi is set up over Bluetooth LE.
// All settings are the #define lines below. Nothing else needs editing.
// =============================================================================

// ------------------------------- SETTINGS ------------------------------------
#define FW_VERSION "1.1.0"
#define PROTO_VERSION 1                 // BLE protocol version, sent in "hello" and mDNS

// Hardware (platformio.ini normally sets these with -D flags)
#ifndef DATA_PIN
#define DATA_PIN 5
#endif
#ifndef CLOCK_PIN
#define CLOCK_PIN 18                    // APA102 / SK9822 only
#endif
#ifndef DEFAULT_LED_COUNT
#define DEFAULT_LED_COUNT 30
#endif
#ifndef MAX_LEDS
#define MAX_LEDS 600
#endif
#ifndef MAX_MILLIAMPS
#define MAX_MILLIAMPS 1500
#endif
#ifndef LED_MODEL
#define LED_MODEL "WS2812B"
#endif
#define BUTTON_PIN 0                    // BOOT button, active low
#define STATUS_LED_PIN -1               // optional status LED, -1 = none (GPIO 2 = onboard LED on many boards)

// Current estimate (mA). Calibrate for 12 V strips.
#define MA_PER_CHANNEL 20.0f            // one channel of one pixel at 255
#define MA_IDLE_PER_LED 1.0f

// Names and network
#define BLE_NAME_PREFIX "LED-Engine-"   // + last 2 MAC bytes, e.g. LED-Engine-A1B2
#define MDNS_PREFIX "led-engine-"       // + same 4 hex digits, lower case
#define HTTP_PORT 80
#define NVS_NAMESPACE "ledeng"

// Bluetooth protocol (the Android app uses exactly these)
#define BLE_SERVICE_UUID "6e4c0001-b5a3-f393-e0a9-e50e24dcca9e"
#define BLE_CMD_UUID     "6e4c0002-b5a3-f393-e0a9-e50e24dcca9e"
#define BLE_EVT_UUID     "6e4c0003-b5a3-f393-e0a9-e50e24dcca9e"
#define BLE_MTU 185                     // largest MTU the device asks for
#define BLE_MAX_MSG 2048                // max bytes of one JSON message
#define PAIR_MAX_ATTEMPTS 5             // wrong pairing proofs per setup session
#define MAX_SCAN_NETS 20

// Timeouts (milliseconds)
#define STA_CONNECT_TIMEOUT_MS 15000    // boot connection to the saved network
#define SETUP_RETRY_MS 30000            // background retry of the saved network in setup mode
#define BLE_SETUP_TIMEOUT_MS 600000     // 10 min without a BLE client ends setup mode
#define JOIN_TIMEOUT_MS 20000           // wifi_join
#define ACK_WAIT_MS 3000                // wait for the app's "ack"

// Button
#define BTN_SETUP_MS 3000               // hold, then release: setup mode
#define BTN_RESET_MS 10000              // hold: factory reset

// LED status colours in setup mode
#define STATUS_PIXELS 5                 // first pixels used for the status light
#define STATUS_BRIGHTNESS 64            // 0..255, used for status colours
#define BREATH_PERIOD_MS 3000
#define FLASH_STEP_MS 300               // one on or off phase (1.7 Hz, under the 3 Hz limit)

// HTTP and storage
#define MAX_BODY_BYTES 8192
#define SAVE_DEBOUNCE_MS 5000
#define DEFAULT_DEVICE_BRIGHTNESS 255

// LED chip family: set by the platformio.ini environment (-D LED_FAMILY_xxx).
// Channel letters: R G B W (warm white) C (cool white).
#if defined(LED_FAMILY_SK6812_RGBW)
  #define LED_CHANNELS 4
  #define DEFAULT_COLOR_ORDER "GRBW"
#elif defined(LED_FAMILY_WS2814) || defined(LED_FAMILY_TM1814)
  #define LED_CHANNELS 4
  #define DEFAULT_COLOR_ORDER "WRGB"
#elif defined(LED_FAMILY_WS2805)
  #define LED_CHANNELS 5
  #define DEFAULT_COLOR_ORDER "GRBWC"
#elif defined(LED_FAMILY_APA102)
  #define LED_CHANNELS 3
  #define DEFAULT_COLOR_ORDER "BGR"
#else
  #ifndef LED_FAMILY_WS2812X
  #define LED_FAMILY_WS2812X
  #endif
  #define LED_CHANNELS 3
  #define DEFAULT_COLOR_ORDER "GRB"
#endif

// ------------------------------- INCLUDES ------------------------------------
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <mdns.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <NimBLEDevice.h>
#include <NeoPixelBus.h>
#include <ArduinoJson.h>
#include <mbedtls/md.h>
#include <mbedtls/gcm.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

namespace led {

// =============================================================================
// 1. EFFECT AND LAYOUT TYPES
// =============================================================================
enum { CH_R = 0, CH_G, CH_B, CH_W, CH_C, CH_COUNT };

constexpr int MAX_LAYERS = 8;
constexpr int MAX_PALETTE = 8;
constexpr int MAX_KEYFRAMES = 16;
constexpr int MAX_EXPR_VARS = 8;

// Expression program. Fixed-size stack machine, compiled once per effect.
constexpr int EXPR_STACK = 32;
constexpr int EXPR_MAX_CHARS = 160;
constexpr int EXPR_MAX_DEPTH = 24;
enum ExprVar { V_I, V_N, V_P, V_U, V_COUNT, V_X, V_Y, V_T, V_PI, V_BUILTINS };
constexpr int EXPR_MAX_SLOTS = V_BUILTINS + 8;

struct Program {
  std::vector<uint16_t> code;          // high byte = opcode, low byte = argument
  std::vector<float> consts;
};

enum class LayerType : uint8_t { Solid, Wave, Mover, Noise, Sparkle, Strobe, Expr };
enum class Blend : uint8_t { Normal, Add, Max, Multiply };
enum class Direction : uint8_t { Forward, Reverse, CenterOut, EdgesIn };
enum class Segment : uint8_t { All, Front, Right, Back, Left };
enum class Transition : uint8_t { Linear, EaseInOut, Step };

struct Layer {
  LayerType type = LayerType::Solid;
  Blend blend = Blend::Normal;
  Direction direction = Direction::Forward;
  Segment segment = Segment::All;
  bool hasRange = false;
  int rangeStart = 0, rangeEnd = 0;
  int paletteSize = 0;
  float palette[MAX_PALETTE][3] = {};
  float speed = 0.5f;
  float w = 0, cw = 0;                 // 0..1
  float fade = 0, waveCount = 2, width = 3, scale = 3, chance = 0.05f, duty = 0.2f;
  int count = 1;
  int varCount = 0;
  Program vars[MAX_EXPR_VARS];
  Program out[CH_COUNT];
  bool hasOut[CH_COUNT] = {};
};

struct Keyframe {
  uint32_t durationMs;
  Transition transition;
  float brightness;                    // 0..255
  float tint[3];
};

struct Effect {
  uint8_t fps = 30;
  uint8_t brightness = 160;
  bool loop = true;
  int layerCount = 0;
  Layer layers[MAX_LAYERS];
  int keyframeCount = 0;
  Keyframe keyframes[MAX_KEYFRAMES];
};

enum class LayoutType : uint8_t { Strip, Ring, Matrix, Room };

struct RoomSegment {
  bool present = false;
  int start = 0, end = 0;
  bool reverse = false;
};

struct Layout {
  LayoutType type = LayoutType::Strip;
  int count = 30;                      // total physical pixels
  float startAngleDeg = 0;
  bool clockwise = true;
  int width = 0, height = 0;
  bool serpentine = true;
  bool originBottom = false, originRight = false;
  RoomSegment seg[4];                  // front, right, back, left
};

struct Frame {
  float px[MAX_LEDS][CH_COUNT];        // 0..1, indexed by PHYSICAL pixel
  int count;
};

// =============================================================================
// 2. EXPRESSIONS: compiler, stack VM, hash and noise
// =============================================================================
static float ledHash(uint32_t a, uint32_t b) {
  uint32_t h = a * 374761393u + b * 668265263u;
  h = (h ^ (h >> 13)) * 1274126177u;
  h ^= h >> 16;
  return h / 4294967295.0f;
}

static uint32_t toU32(float v) {       // avoids undefined float to int conversion
  if (!(v > -2.0e9f && v < 2.0e9f)) return 0;
  return (uint32_t)(int32_t)v;
}

static float ledRand(float seed) { return ledHash(toU32(floorf(seed * 1000.0f)), 0); }

static float ledNoise(float v) {
  if (!isfinite(v)) return 0;
  float f = floorf(v);
  float k = v - f;
  k = k * k * (3.0f - 2.0f * k);
  uint32_t i = toU32(f);
  float a = ledHash(i, 1), b = ledHash(i + 1u, 1);
  return a + (b - a) * k;
}

namespace {

enum Op : uint8_t {
  OP_CONST, OP_VAR, OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_NEG,
  OP_SIN, OP_COS, OP_ABS, OP_MIN, OP_MAX, OP_POW, OP_SQRT, OP_FRACT, OP_FLOOR,
  OP_CLAMP, OP_MIX, OP_STEP, OP_SMOOTHSTEP, OP_NOISE, OP_RAND
};

struct Func { const char* name; Op op; int args; };
const Func FUNCS[] = {
  {"sin", OP_SIN, 1}, {"cos", OP_COS, 1}, {"abs", OP_ABS, 1}, {"min", OP_MIN, 2},
  {"max", OP_MAX, 2}, {"pow", OP_POW, 2}, {"sqrt", OP_SQRT, 1}, {"fract", OP_FRACT, 1},
  {"floor", OP_FLOOR, 1}, {"clamp", OP_CLAMP, 3}, {"mix", OP_MIX, 3},
  {"step", OP_STEP, 2}, {"smoothstep", OP_SMOOTHSTEP, 3}, {"noise", OP_NOISE, 1},
  {"rand", OP_RAND, 1}
};
const char* const BUILTINS[V_BUILTINS] = {"i", "n", "p", "u", "count", "x", "y", "t", "pi"};

bool isAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }

struct Compiler {
  const char* s;
  const char* const* names;
  int nameCount;
  Program& prog;
  const char* error;
  int depth;
  int stack;

  Compiler(const char* src, const char* const* n, int nc, Program& p)
      : s(src), names(n), nameCount(nc), prog(p), error(nullptr), depth(0), stack(0) {}

  bool fail(const char* msg) { if (!error) error = msg; return false; }
  void skip() { while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++; }
  bool take(char c) { skip(); if (*s != c) return false; s++; return true; }

  bool emit(Op op, int arg, int delta) {
    prog.code.push_back((uint16_t)((op << 8) | (arg & 0xFF)));
    stack += delta;
    if (stack > EXPR_STACK) return fail("expression too complex");
    return true;
  }

  bool expr() {
    if (!term()) return false;
    for (;;) {
      if (take('+')) { if (!term() || !emit(OP_ADD, 0, -1)) return false; }
      else if (take('-')) { if (!term() || !emit(OP_SUB, 0, -1)) return false; }
      else return true;
    }
  }

  bool term() {
    if (!unary()) return false;
    for (;;) {
      if (take('*')) { if (!unary() || !emit(OP_MUL, 0, -1)) return false; }
      else if (take('/')) { if (!unary() || !emit(OP_DIV, 0, -1)) return false; }
      else if (take('%')) { if (!unary() || !emit(OP_MOD, 0, -1)) return false; }
      else return true;
    }
  }

  bool unary() {
    if (++depth > EXPR_MAX_DEPTH) return fail("expression nested too deeply");
    bool ok;
    if (take('-')) ok = unary() && emit(OP_NEG, 0, 0);
    else ok = primary();
    depth--;
    return ok;
  }

  bool primary() {
    skip();
    if (take('(')) return expr() && (take(')') || fail("missing )"));
    if (isDigit(*s) || *s == '.') {
      char buf[24];
      int n = 0, dots = 0;
      while ((isDigit(*s) || *s == '.') && n < 23) {
        if (*s == '.') dots++;
        buf[n++] = *s++;
      }
      buf[n] = 0;
      if (dots > 1 || (n == 1 && buf[0] == '.') || isDigit(*s) || *s == '.') return fail("bad number");
      if (prog.consts.size() > 255) return fail("too many constants");
      prog.consts.push_back(strtof(buf, nullptr));
      return emit(OP_CONST, (int)prog.consts.size() - 1, 1);
    }
    if (!isAlpha(*s)) return fail("syntax error in expression");
    char id[32];
    int n = 0;
    while (isAlpha(*s) || isDigit(*s)) {
      if (n >= 31) return fail("name too long");
      id[n++] = *s++;
    }
    id[n] = 0;
    skip();
    if (*s == '(') {
      s++;
      for (const Func& f : FUNCS) {
        if (strcmp(id, f.name) != 0) continue;
        for (int a = 0; a < f.args; a++) {
          if (a && !take(',')) return fail("wrong number of arguments");
          if (!expr()) return false;
        }
        if (!take(')')) return fail("wrong number of arguments");
        return emit(f.op, 0, 1 - f.args);
      }
      return fail("unknown function");
    }
    for (int v = 0; v < nameCount; v++)
      if (strcmp(id, names[v]) == 0) return emit(OP_VAR, V_BUILTINS + v, 1);
    for (int v = 0; v < V_BUILTINS; v++)
      if (strcmp(id, BUILTINS[v]) == 0) return emit(OP_VAR, v, 1);
    return fail("unknown variable");
  }
};

}  // namespace

static bool exprIsValidVarName(const char* name) {
  if (!name || !isAlpha(name[0]) || strlen(name) > 31) return false;
  for (const char* c = name; *c; c++)
    if (!isAlpha(*c) && !isDigit(*c)) return false;
  for (const char* b : BUILTINS) if (strcmp(name, b) == 0) return false;
  for (const Func& f : FUNCS) if (strcmp(name, f.name) == 0) return false;
  return true;
}

static bool exprCompile(const char* src, const char* const* names, int nameCount,
                        Program& out, const char** error) {
  out.code.clear();
  out.consts.clear();
  if (!src || strlen(src) > EXPR_MAX_CHARS) {
    if (error) *error = "expression longer than 160 characters";
    return false;
  }
  Compiler c(src, names, nameCount, out);
  bool ok = c.expr();
  c.skip();
  if (ok && *c.s) ok = c.fail("unexpected character in expression");
  if (!ok && error) *error = c.error ? c.error : "bad expression";
  return ok;
}

static float exprEval(const Program& prog, const float* slots) {
  float st[EXPR_STACK];
  int sp = 0;                          // depth was verified at compile time
  for (uint16_t ins : prog.code) {
    uint8_t arg = ins & 0xFF;
    switch ((Op)(ins >> 8)) {
      case OP_CONST: st[sp++] = prog.consts[arg]; break;
      case OP_VAR:   st[sp++] = slots[arg]; break;
      case OP_ADD:   sp--; st[sp - 1] += st[sp]; break;
      case OP_SUB:   sp--; st[sp - 1] -= st[sp]; break;
      case OP_MUL:   sp--; st[sp - 1] *= st[sp]; break;
      case OP_DIV:   sp--; st[sp - 1] /= st[sp]; break;
      case OP_MOD:   sp--; st[sp - 1] = fmodf(st[sp - 1], st[sp]); break;
      case OP_NEG:   st[sp - 1] = -st[sp - 1]; break;
      case OP_SIN:   st[sp - 1] = sinf(st[sp - 1]); break;
      case OP_COS:   st[sp - 1] = cosf(st[sp - 1]); break;
      case OP_ABS:   st[sp - 1] = fabsf(st[sp - 1]); break;
      case OP_MIN:   sp--; st[sp - 1] = fminf(st[sp - 1], st[sp]); break;
      case OP_MAX:   sp--; st[sp - 1] = fmaxf(st[sp - 1], st[sp]); break;
      case OP_POW:   sp--; st[sp - 1] = powf(st[sp - 1], st[sp]); break;
      case OP_SQRT:  st[sp - 1] = sqrtf(st[sp - 1]); break;
      case OP_FRACT: st[sp - 1] -= floorf(st[sp - 1]); break;
      case OP_FLOOR: st[sp - 1] = floorf(st[sp - 1]); break;
      case OP_CLAMP: sp -= 2; st[sp - 1] = fminf(fmaxf(st[sp - 1], st[sp]), st[sp + 1]); break;
      case OP_MIX:   sp -= 2; st[sp - 1] += (st[sp] - st[sp - 1]) * st[sp + 1]; break;
      case OP_STEP:  sp--; st[sp - 1] = st[sp] < st[sp - 1] ? 0.0f : 1.0f; break;
      case OP_SMOOTHSTEP: {
        sp -= 2;
        float a = st[sp - 1], b = st[sp], v = st[sp + 1];
        float k = a == b ? (v < a ? 0.0f : 1.0f) : fminf(fmaxf((v - a) / (b - a), 0.0f), 1.0f);
        st[sp - 1] = k * k * (3.0f - 2.0f * k);
        break;
      }
      case OP_NOISE: st[sp - 1] = ledNoise(st[sp - 1]); break;
      case OP_RAND:  st[sp - 1] = ledRand(st[sp - 1]); break;
    }
  }
  return sp ? st[sp - 1] : 0.0f;
}

// =============================================================================
// 3. RENDERER (logical order first, then mapped to physical pixels)
// =============================================================================
namespace {

Layout lay;
// Large buffers are allocated once at boot (too big for static DRAM with Wi-Fi).
uint16_t* physOf;                      // logical -> physical
float *posX, *posY;                    // by logical index
float (*work)[CH_COUNT];               // by logical index
uint16_t* sel;                         // pixels covered by the current layer
int32_t (*lastSpark)[MAX_LEDS];
int32_t doneStep[MAX_LAYERS];

// flash guard
float (*prevOut)[CH_COUNT];
float extremum = 0;
int trend = 0;
uint32_t flips[6];
int flipCount = 0, flipHead = 0;

float fract(float v) { return v - floorf(v); }
float clamp01(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }  // NaN gives 0

void palette(const Layer& l, float v, float* rgb) {
  float f = fract(v) * l.paletteSize;
  int base = (int)f;
  float k = f - base;
  int a = base % l.paletteSize, b = (a + 1) % l.paletteSize;
  for (int c = 0; c < 3; c++)
    rgb[c] = l.palette[a][c] + (l.palette[b][c] - l.palette[a][c]) * k;
}

float mapU(Direction d, float p) {
  switch (d) {
    case Direction::Reverse:   return 1.0f - p;
    case Direction::CenterOut: return fabsf(p - 0.5f) * 2.0f;
    case Direction::EdgesIn:   return 1.0f - fabsf(p - 0.5f) * 2.0f;
    default:                   return p;
  }
}

// Logical pixels covered by a layer, in logical order.
int selectPixels(const Layer& l) {
  int a = 0, b = lay.count - 1;
  if (l.hasRange) {
    a = l.rangeStart;
    b = l.rangeEnd;
  } else if (lay.type == LayoutType::Room && l.segment != Segment::All) {
    const RoomSegment& s = lay.seg[(int)l.segment - 1];
    if (!s.present) return 0;
    a = s.start;
    b = s.end;
  }
  int n = 0;
  for (int i = 0; i < lay.count; i++) {
    // Room: ranges are strip pixel numbers. Others: logical numbers.
    int key = lay.type == LayoutType::Room ? physOf[i] : i;
    if (key >= a && key <= b) sel[n++] = (uint16_t)i;
  }
  return n;
}

void blendPixel(Blend mode, float* below, const float* c, float a) {
  for (int k = 0; k < CH_COUNT; k++) {
    float s = c[k], d = below[k];
    switch (mode) {
      case Blend::Add:      d = fminf(1.0f, d + s * a); break;
      case Blend::Max:      d = fmaxf(d, s * a); break;
      case Blend::Multiply: d = d * ((1.0f - a) + s * a); break;
      default:              d = d * (1.0f - a) + s * a; break;
    }
    below[k] = d;
  }
}

void updateSparks(int li, const Layer& l, int n, float t) {
  float rate = l.speed * 10.0f;
  if (rate <= 0) return;
  int32_t s = (int32_t)floorf(t * rate);
  int32_t from = s - (int32_t)ceilf(l.fade * rate) - 1;
  if (from < doneStep[li] + 1) from = doneStep[li] + 1;
  if (from < 0) from = 0;
  for (int32_t step = from; step <= s; step++)
    for (int j = 0; j < n; j++)
      if (ledHash(sel[j], (uint32_t)step) < l.chance) lastSpark[li][sel[j]] = step;
  doneStep[li] = s;
}

void renderLayer(int li, const Layer& l, float seconds) {
  int n = selectPixels(l);
  if (n == 0) return;
  float t = seconds * l.speed;
  if (l.type == LayerType::Sparkle) updateSparks(li, l, n, seconds);

  bool mirrored = l.direction == Direction::CenterOut || l.direction == Direction::EdgesIn;
  float unitPx = mirrored ? n / 2.0f : (float)n;   // pixels per unit of u
  if (unitPx < 1) unitPx = 1;
  float headLen = l.width / unitPx;

  float slots[EXPR_MAX_SLOTS] = {};
  slots[V_COUNT] = (float)lay.count;
  slots[V_T] = t;
  slots[V_PI] = 3.14159265f;

  for (int j = 0; j < n; j++) {
    int i = sel[j];
    float p = n > 1 ? (float)j / (n - 1) : 0.0f;
    float u = mapU(l.direction, p);
    float c[CH_COUNT] = {0, 0, 0, l.w, l.cw};
    float a = 1.0f;

    switch (l.type) {
      case LayerType::Solid:
        if (l.paletteSize == 1) memcpy(c, l.palette[0], 3 * sizeof(float));
        else palette(l, u - t, c);
        break;
      case LayerType::Wave: {
        float phase = u - t;
        palette(l, phase, c);
        float k = 1.0f - l.fade * (0.5f - 0.5f * cosf(6.2831853f * l.waveCount * phase));
        for (int q = 0; q < CH_COUNT; q++) c[q] *= k;
        break;
      }
      case LayerType::Mover: {
        a = 0;
        int best = 0;
        for (int h = 0; h < l.count; h++) {
          float d = fract(fract(t + (float)h / l.count) - u);  // distance behind head
          float v = 0;
          if (d < headLen) v = 1.0f;
          else if (l.fade > 0 && d < headLen + l.fade) v = 1.0f - (d - headLen) / l.fade;
          if (v > a) { a = v; best = h; }
        }
        memcpy(c, l.palette[best % l.paletteSize], 3 * sizeof(float));
        break;
      }
      case LayerType::Noise:
        palette(l, ledNoise(u * l.scale + t), c);
        break;
      case LayerType::Sparkle: {
        a = 0;
        int32_t s = lastSpark[li][i];
        float rate = l.speed * 10.0f;
        if (s >= 0 && rate > 0 && l.fade > 0) {
          a = clamp01(1.0f - (seconds - s / rate) / l.fade);
          int idx = (int)(ledHash((uint32_t)i, (uint32_t)s + 7919u) * l.paletteSize);
          if (idx >= l.paletteSize) idx = l.paletteSize - 1;
          memcpy(c, l.palette[idx], 3 * sizeof(float));
        }
        break;
      }
      case LayerType::Strobe: {
        int flash = (int)floorf(t);
        memcpy(c, l.palette[flash % l.paletteSize], 3 * sizeof(float));
        a = (l.speed > 0 && fract(t) < l.duty) ? 1.0f : 0.0f;
        break;
      }
      case LayerType::Expr: {
        slots[V_I] = (float)i;
        slots[V_N] = lay.count > 1 ? (float)i / (lay.count - 1) : 0.0f;
        slots[V_P] = p;
        slots[V_U] = u;
        slots[V_X] = posX[i];
        slots[V_Y] = posY[i];
        for (int v = 0; v < l.varCount; v++)
          slots[V_BUILTINS + v] = exprEval(l.vars[v], slots);
        for (int q = 0; q < CH_COUNT; q++)
          if (l.hasOut[q]) c[q] = clamp01(exprEval(l.out[q], slots));
        break;
      }
    }
    if (a > 0 || l.blend == Blend::Normal) blendPixel(l.blend, work[i], c, a);
  }
}

// Brightness (0..255) and tint at a point of the keyframe timeline.
void timeline(const Effect& fx, uint32_t ms, float& bright, float* tint) {
  bright = fx.brightness;
  tint[0] = tint[1] = tint[2] = 1.0f;
  int n = fx.keyframeCount;
  if (n == 0) return;
  uint32_t total = 0;
  for (int k = 0; k < n; k++) total += fx.keyframes[k].durationMs;
  if (fx.loop) ms %= total;
  else if (ms >= total) {
    bright = fx.keyframes[n - 1].brightness;
    memcpy(tint, fx.keyframes[n - 1].tint, 3 * sizeof(float));
    return;
  }
  int k = 0;
  while (k < n - 1 && ms >= fx.keyframes[k].durationMs) ms -= fx.keyframes[k++].durationMs;
  const Keyframe& to = fx.keyframes[k];
  const Keyframe* from = k > 0 ? &fx.keyframes[k - 1] : (fx.loop ? &fx.keyframes[n - 1] : nullptr);
  float f = (float)ms / to.durationMs;
  if (to.transition == Transition::EaseInOut) f = f * f * (3.0f - 2.0f * f);
  else if (to.transition == Transition::Step) f = 0.0f;   // jumps when the duration ends
  float fromB = from ? from->brightness : (float)fx.brightness;
  bright = fromB + (to.brightness - fromB) * f;
  for (int c = 0; c < 3; c++) {
    float a = from ? from->tint[c] : 1.0f;
    tint[c] = a + (to.tint[c] - a) * f;
  }
}

// Allows at most 6 large brightness swings (3 flashes) per second.
bool flashAllowed(float lum, uint32_t now) {
  const float SWING = 0.10f;
  if ((trend > 0 && lum > extremum) || (trend < 0 && lum < extremum)) {
    extremum = lum;
    return true;
  }
  float diff = lum - extremum;
  if (fabsf(diff) < SWING) return true;
  if (flipCount == 6 && now - flips[flipHead] < 950) return false;
  flips[flipHead] = now;
  flipHead = (flipHead + 1) % 6;
  if (flipCount < 6) flipCount++;
  trend = diff > 0 ? 1 : -1;
  extremum = lum;
  return true;
}

}  // namespace

static bool rendererInit() {
  physOf = new (std::nothrow) uint16_t[MAX_LEDS]();
  posX = new (std::nothrow) float[MAX_LEDS]();
  posY = new (std::nothrow) float[MAX_LEDS]();
  sel = new (std::nothrow) uint16_t[MAX_LEDS]();
  work = new (std::nothrow) float[MAX_LEDS][CH_COUNT]();
  prevOut = new (std::nothrow) float[MAX_LEDS][CH_COUNT]();
  lastSpark = new (std::nothrow) int32_t[MAX_LAYERS][MAX_LEDS]();
  return physOf && posX && posY && sel && work && prevOut && lastSpark;
}

static void rendererReset() {
  memset(lastSpark, 0xFF, sizeof(int32_t) * MAX_LAYERS * MAX_LEDS);   // all -1
  for (int l = 0; l < MAX_LAYERS; l++) doneStep[l] = -1;
}

static void rendererSetLayout(const Layout& layout) {
  lay = layout;
  if (lay.count > MAX_LEDS) lay.count = MAX_LEDS;
  int n = lay.count;
  for (int i = 0; i < n; i++) {
    physOf[i] = (uint16_t)i;
    posX[i] = n > 1 ? (float)i / (n - 1) : 0.0f;
    posY[i] = 0;
  }
  if (lay.type == LayoutType::Ring) {
    for (int i = 0; i < n; i++) {
      float deg = lay.startAngleDeg + (lay.clockwise ? 360.0f : -360.0f) * i / n;
      float rad = deg * 3.14159265f / 180.0f;
      posX[i] = 0.5f + 0.5f * sinf(rad);
      posY[i] = 0.5f - 0.5f * cosf(rad);
    }
  } else if (lay.type == LayoutType::Matrix) {
    int w = lay.width, h = lay.height;
    for (int i = 0; i < n; i++) {
      int row = i / w, col = i % w;
      posX[i] = w > 1 ? (float)col / (w - 1) : 0.0f;
      posY[i] = h > 1 ? (float)row / (h - 1) : 0.0f;
      int pr = lay.originBottom ? h - 1 - row : row;
      int pc = lay.originRight ? w - 1 - col : col;
      if (lay.serpentine && (pr & 1)) pc = w - 1 - pc;
      physOf[i] = (uint16_t)(pr * w + pc);
    }
  } else if (lay.type == LayoutType::Room) {
    for (int s = 0; s < 4; s++) {
      const RoomSegment& g = lay.seg[s];
      if (!g.present) continue;
      int len = g.end - g.start + 1;
      for (int k = 0; k < len; k++) {
        int i = g.start + k;                       // logical: clockwise
        physOf[i] = (uint16_t)(g.reverse ? g.end - k : i);
        float f = len > 1 ? (float)k / (len - 1) : 0.5f;
        if (s == 0)      { posX[i] = f;        posY[i] = 0; }
        else if (s == 1) { posX[i] = 1;        posY[i] = f; }
        else if (s == 2) { posX[i] = 1.0f - f; posY[i] = 1; }
        else             { posX[i] = 0;        posY[i] = 1.0f - f; }
      }
    }
  }
  rendererReset();
}

// elapsedMs = time since the effect started, nowMs = monotonic clock.
static void rendererRender(const Effect& fx, uint32_t elapsedMs, uint32_t nowMs, Frame& out) {
  int n = lay.count;
  float seconds = elapsedMs * 0.001f;
  memset(work, 0, sizeof(float) * CH_COUNT * MAX_LEDS);
  for (int l = 0; l < fx.layerCount; l++) renderLayer(l, fx.layers[l], seconds);

  float bright, tint[3];
  timeline(fx, elapsedMs, bright, tint);
  float scale = clamp01(bright / 255.0f);

  out.count = n;
  float lum = 0;
  for (int i = 0; i < n; i++) {
    float* d = out.px[physOf[i]];
    for (int c = 0; c < CH_COUNT; c++)
      d[c] = clamp01(work[i][c] * (c < 3 ? tint[c] : 1.0f) * scale);
    lum += fminf(1.0f, 0.2126f * d[0] + 0.7152f * d[1] + 0.0722f * d[2] + d[3] + d[4]);
  }
  if (flashAllowed(lum / n, nowMs)) memcpy(prevOut, out.px, sizeof(float) * CH_COUNT * n);
  else memcpy(out.px, prevOut, sizeof(float) * CH_COUNT * n);
}

// =============================================================================
// 4. EFFECT AND LAYOUT JSON PARSER
// =============================================================================
namespace {

bool fail(char* err, size_t n, const char* msg) {
  snprintf(err, n, "%s", msg);
  return false;
}

float num(JsonVariantConst v, float def, float lo, float hi) {
  if (!v.is<float>()) return def;
  float f = v.as<float>();
  if (!isfinite(f)) return def;
  return f < lo ? lo : (f > hi ? hi : f);
}

// Index of a string in a list; def when absent, -1 when not allowed.
int choice(JsonVariantConst v, const char* const* list, int count, int def) {
  if (v.isNull()) return def;
  const char* s = v.as<const char*>();
  if (!s) return -1;
  for (int i = 0; i < count; i++)
    if (strcmp(s, list[i]) == 0) return i;
  return -1;
}

bool color(JsonVariantConst v, float* rgb) {
  const char* s = v.as<const char*>();
  if (!s || s[0] != '#' || strlen(s) != 7) return false;
  for (int i = 1; i < 7; i++)
    if (!strchr("0123456789abcdefABCDEF", s[i])) return false;
  long x = strtol(s + 1, nullptr, 16);
  rgb[0] = ((x >> 16) & 255) / 255.0f;
  rgb[1] = ((x >> 8) & 255) / 255.0f;
  rgb[2] = (x & 255) / 255.0f;
  return true;
}

const char* const TYPES[] = {"solid", "wave", "mover", "noise", "sparkle", "strobe", "expr"};
const char* const BLENDS[] = {"normal", "add", "max", "multiply"};
const char* const DIRS[] = {"forward", "reverse", "center_out", "edges_in"};
const char* const SEGS[] = {"all", "front", "right", "back", "left"};
const char* const TRANS[] = {"linear", "ease_in_out", "step"};
const char* const OUTS[] = {"r", "g", "b", "w", "cw"};

bool parseExpr(JsonVariantConst e, Layer& l, char* err, size_t errLen) {
  if (!e.is<JsonObjectConst>()) return fail(err, errLen, "expr layer needs an \"expr\" object");
  const char* names[MAX_EXPR_VARS];
  const char* why = "bad expression";
  JsonVariantConst vars = e["vars"];
  if (!vars.isNull()) {
    if (!vars.is<JsonObjectConst>()) return fail(err, errLen, "expr.vars must be an object");
    for (JsonPairConst kv : vars.as<JsonObjectConst>()) {
      if (l.varCount >= MAX_EXPR_VARS) return fail(err, errLen, "more than 8 expr vars");
      const char* name = kv.key().c_str();
      const char* src = kv.value().as<const char*>();
      if (!exprIsValidVarName(name)) return fail(err, errLen, "invalid expr var name");
      if (!src) return fail(err, errLen, "expr vars must be strings");
      if (!exprCompile(src, names, l.varCount, l.vars[l.varCount], &why))
        return fail(err, errLen, why);
      names[l.varCount++] = name;
    }
  }
  for (int c = 0; c < CH_COUNT; c++) {
    JsonVariantConst v = e[OUTS[c]];
    if (v.isNull()) continue;
    const char* src = v.as<const char*>();
    if (!src) return fail(err, errLen, "expr channels must be strings");
    if (!exprCompile(src, names, l.varCount, l.out[c], &why)) return fail(err, errLen, why);
    l.hasOut[c] = true;
  }
  return true;
}

bool parseLayer(JsonVariantConst j, Layer& l, char* err, size_t errLen) {
  if (!j.is<JsonObjectConst>()) return fail(err, errLen, "layer must be an object");
  int type = choice(j["type"], TYPES, 7, -1);
  if (type < 0) return fail(err, errLen, "unknown or missing layer type");
  int blend = choice(j["blend"], BLENDS, 4, 0);
  int dir = choice(j["direction"], DIRS, 4, 0);
  int seg = choice(j["segment"], SEGS, 5, 0);
  if (blend < 0) return fail(err, errLen, "unknown blend");
  if (dir < 0) return fail(err, errLen, "unknown direction");
  if (seg < 0) return fail(err, errLen, "unknown segment");
  l.type = (LayerType)type;
  l.blend = (Blend)blend;
  l.direction = (Direction)dir;
  l.segment = (Segment)seg;

  JsonVariantConst range = j["range"];
  if (!range.isNull()) {
    JsonArrayConst r = range.as<JsonArrayConst>();
    if (r.size() != 2 || !r[0].is<int>() || !r[1].is<int>())
      return fail(err, errLen, "range must be [start, end]");
    l.rangeStart = r[0].as<int>();
    l.rangeEnd = r[1].as<int>();
    if (l.rangeStart < 0 || l.rangeEnd < l.rangeStart) return fail(err, errLen, "invalid range");
    l.hasRange = true;
  }

  JsonVariantConst pal = j["palette"];
  // The app writes every default, so an expr layer arrives with "palette": [].
  bool noPalette = pal.isNull() || (l.type == LayerType::Expr && pal.is<JsonArrayConst>() &&
                                    pal.as<JsonArrayConst>().size() == 0);
  if (!noPalette) {
    JsonArrayConst a = pal.as<JsonArrayConst>();
    if (a.size() < 1 || a.size() > MAX_PALETTE) return fail(err, errLen, "palette needs 1 to 8 colors");
    for (JsonVariantConst c : a)
      if (!color(c, l.palette[l.paletteSize++])) return fail(err, errLen, "colors must be #RRGGBB");
  } else if (l.type != LayerType::Expr) {
    return fail(err, errLen, "palette is required");
  }

  JsonVariantConst p = j["params"];
  l.speed = num(j["speed"], 0.5f, 0, l.type == LayerType::Strobe ? 3.0f : 10.0f);
  l.w = num(p["w"], 0, 0, 255) / 255.0f;
  l.cw = num(p["cw"], 0, 0, 255) / 255.0f;
  float fadeDef = l.type == LayerType::Wave ? 0.6f : (l.type == LayerType::Mover ? 0.2f : 0.4f);
  float fadeMax = l.type == LayerType::Sparkle ? 2.0f : 1.0f;
  l.fade = num(p["fade"], fadeDef, 0, fadeMax);
  l.waveCount = num(p["wave_count"], 2, 0, 50);
  l.width = num(p["width"], 3, 1, MAX_LEDS);
  l.count = (int)num(p["count"], 1, 1, 16);
  l.scale = num(p["scale"], 3, 0, 100);
  l.chance = num(p["chance"], 0.05f, 0, 1);
  l.duty = num(p["duty"], 0.2f, 0, 1);

  if (l.type == LayerType::Expr) return parseExpr(j["expr"], l, err, errLen);
  return true;
}

size_t utf8Length(const char* s) {
  size_t n = 0;
  for (; *s; s++)
    if ((*s & 0xC0) != 0x80) n++;
  return n;
}

bool fill(JsonDocument& doc, Effect& fx, char* err, size_t errLen) {
  if (!doc["blocked"].is<bool>()) return fail(err, errLen, "\"blocked\" is required");
  if (doc["blocked"].as<bool>()) return fail(err, errLen, "effect is blocked");
  const char* name = doc["name"].as<const char*>();
  if (!name || !*name || utf8Length(name) > 32)
    return fail(err, errLen, "\"name\" must be 1 to 32 characters");
  fx.fps = (uint8_t)num(doc["fps"], 30, 10, 60);
  fx.brightness = (uint8_t)num(doc["brightness"], 160, 0, 255);
  fx.loop = doc["loop"] | true;

  JsonArrayConst layers = doc["layers"].as<JsonArrayConst>();
  if (layers.size() < 1 || layers.size() > MAX_LAYERS)
    return fail(err, errLen, "\"layers\" needs 1 to 8 entries");
  for (JsonVariantConst j : layers)
    if (!parseLayer(j, fx.layers[fx.layerCount++], err, errLen)) return false;

  JsonVariantConst kfs = doc["keyframes"];
  if (!kfs.isNull()) {
    if (!kfs.is<JsonArrayConst>() || kfs.as<JsonArrayConst>().size() > MAX_KEYFRAMES)
      return fail(err, errLen, "\"keyframes\" must be an array of at most 16");
    for (JsonVariantConst j : kfs.as<JsonArrayConst>()) {
      if (!j["duration_ms"].is<float>()) return fail(err, errLen, "keyframe needs duration_ms");
      Keyframe& k = fx.keyframes[fx.keyframeCount++];
      // 167 ms minimum keeps step keyframes at or below 3 flashes per second.
      k.durationMs = (uint32_t)num(j["duration_ms"], 1000, 167, 3600000);
      int tr = choice(j["transition"], TRANS, 3, 0);
      if (tr < 0) return fail(err, errLen, "unknown transition");
      k.transition = (Transition)tr;
      k.brightness = num(j["brightness"], fx.brightness, 0, 255);
      k.tint[0] = k.tint[1] = k.tint[2] = 1.0f;
      if (!j["color"].isNull() && !color(j["color"], k.tint))
        return fail(err, errLen, "keyframe color must be #RRGGBB");
    }
  }
  return true;
}

bool parseJson(JsonDocument& doc, const char* json, size_t len, char* err, size_t errLen) {
  DeserializationError e =
      deserializeJson(doc, json, len, DeserializationOption::NestingLimit(10));
  if (e) {
    snprintf(err, errLen, "invalid JSON: %s", e.c_str());
    return false;
  }
  if (!doc.is<JsonObject>()) return fail(err, errLen, "body must be a JSON object");
  return true;
}

bool validOrder(const char* s) {
  if (!s || strlen(s) != LED_CHANNELS) return false;
  const char* all = "RGBWC";
  for (int i = 0; i < LED_CHANNELS; i++)
    if (!strchr(s, all[i])) return false;
  return true;
}

}  // namespace

// Returns a heap-allocated Effect (caller deletes), or nullptr with err filled.
static Effect* parseEffect(const char* json, size_t len, char* err, size_t errLen) {
  JsonDocument doc;
  if (!parseJson(doc, json, len, err, errLen)) return nullptr;
  Effect* fx = new (std::nothrow) Effect();
  if (!fx) {
    fail(err, errLen, "out of memory");
    return nullptr;
  }
  if (!fill(doc, *fx, err, errLen)) {
    delete fx;
    return nullptr;
  }
  return fx;
}

// Updates layout and/or colorOrder (buffer of 6). Written only on success.
static bool parseLayout(const char* json, size_t len, Layout& layout, char* colorOrder,
                        char* err, size_t errLen) {
  JsonDocument doc;
  if (!parseJson(doc, json, len, err, errLen)) return false;

  const char* order = doc["color_order"].as<const char*>();
  if (!doc["color_order"].isNull() && !validOrder(order))
    return fail(err, errLen, "color_order does not match this LED type");

  JsonVariantConst j = doc["layout"].isNull() ? doc.as<JsonVariantConst>()
                                              : doc["layout"].as<JsonVariantConst>();
  if (j["type"].isNull()) {
    if (!order) return fail(err, errLen, "layout \"type\" is required");
    strcpy(colorOrder, order);
    return true;
  }

  const char* const KINDS[] = {"strip", "ring", "matrix", "room"};
  int kind = choice(j["type"], KINDS, 4, -1);
  if (kind < 0) return fail(err, errLen, "unknown layout type");
  Layout l;
  l.type = (LayoutType)kind;
  long count = 0;

  if (l.type == LayoutType::Strip || l.type == LayoutType::Ring) {
    count = j["count"] | 0L;
    l.startAngleDeg = num(j["start_angle_deg"], 0, -360, 360);
    l.clockwise = j["clockwise"] | true;
  } else if (l.type == LayoutType::Matrix) {
    long w = j["width"] | 0L, h = j["height"] | 0L;
    if (w < 1 || h < 1 || w > MAX_LEDS || h > MAX_LEDS)
      return fail(err, errLen, "matrix needs width and height");
    l.width = (int)w;
    l.height = (int)h;
    count = w * h;
    l.serpentine = j["serpentine"] | true;
    const char* const ORIGINS[] = {"top_left", "top_right", "bottom_left", "bottom_right"};
    int o = choice(j["origin"], ORIGINS, 4, 0);
    if (o < 0) return fail(err, errLen, "unknown origin");
    l.originRight = (o & 1) != 0;
    l.originBottom = (o & 2) != 0;
  } else {
    count = j["total_leds"] | 0L;
  }
  if (count < 1 || count > MAX_LEDS) return fail(err, errLen, "LED count out of range");
  l.count = (int)count;

  if (l.type == LayoutType::Room) {
    bool any = false;
    for (int s = 0; s < 4; s++) {
      JsonVariantConst g = j["segments"][SEGS[s + 1]];
      if (g.isNull()) continue;
      long a = g["start"] | -1L, b = g["end"] | -1L;
      if (a < 0 || b < a || b >= count) return fail(err, errLen, "segment outside total_leds");
      const char* const SD[] = {"forward", "reverse"};
      int d = choice(g["direction"], SD, 2, 0);
      if (d < 0) return fail(err, errLen, "segment direction must be forward or reverse");
      for (int q = 0; q < s; q++)
        if (l.seg[q].present && a <= l.seg[q].end && b >= l.seg[q].start)
          return fail(err, errLen, "segments overlap");
      l.seg[s].present = true;
      l.seg[s].start = (int)a;
      l.seg[s].end = (int)b;
      l.seg[s].reverse = d == 1;
      any = true;
    }
    if (!any) return fail(err, errLen, "room needs segments");
  }

  layout = l;
  if (order) strcpy(colorOrder, order);
  return true;
}

static size_t serializeLayout(const Layout& l, const char* colorOrder, char* buf, size_t len) {
  JsonDocument doc;
  const char* const KINDS[] = {"strip", "ring", "matrix", "room"};
  const char* const ORIGINS[] = {"top_left", "top_right", "bottom_left", "bottom_right"};
  doc["type"] = KINDS[(int)l.type];
  if (l.type == LayoutType::Strip) {
    doc["count"] = l.count;
  } else if (l.type == LayoutType::Ring) {
    doc["count"] = l.count;
    doc["start_angle_deg"] = l.startAngleDeg;
    doc["clockwise"] = l.clockwise;
  } else if (l.type == LayoutType::Matrix) {
    doc["width"] = l.width;
    doc["height"] = l.height;
    doc["serpentine"] = l.serpentine;
    doc["origin"] = ORIGINS[(l.originBottom ? 2 : 0) + (l.originRight ? 1 : 0)];
  } else {
    doc["total_leds"] = l.count;
    for (int s = 0; s < 4; s++) {
      if (!l.seg[s].present) continue;
      JsonObject g = doc["segments"][SEGS[s + 1]].to<JsonObject>();
      g["start"] = l.seg[s].start;
      g["end"] = l.seg[s].end;
      g["direction"] = l.seg[s].reverse ? "reverse" : "forward";
    }
  }
  doc["color_order"] = colorOrder;
  return serializeJson(doc, buf, len);
}

// =============================================================================
// 5. LED OUTPUT (NeoPixelBus). Colour order is applied here at run time.
// =============================================================================
#if defined(LED_FAMILY_SK6812_RGBW)
typedef NeoPixelBus<NeoGrbwFeature, NeoEsp32Rmt0Sk6812Method> Strip;
#elif defined(LED_FAMILY_WS2814)
typedef NeoPixelBus<NeoGrbwFeature, NeoEsp32Rmt0Ws2812xMethod> Strip;
#elif defined(LED_FAMILY_TM1814)
typedef NeoPixelBus<NeoWrgbTm1814Feature, NeoEsp32Rmt0Tm1814Method> Strip;
#elif defined(LED_FAMILY_WS2805)
typedef NeoPixelBus<NeoGrbwwFeature, NeoEsp32Rmt0Ws2805Method> Strip;
#elif defined(LED_FAMILY_APA102)
typedef NeoPixelBus<DotStarBgrFeature, DotStarMethod> Strip;
#else
typedef NeoPixelBus<NeoGrbFeature, NeoEsp32Rmt0Ws2812xMethod> Strip;
#endif

static Strip* strip = nullptr;
static int stripCount = 0;

// b[k] = k-th byte on the wire.
static void setWire(int i, const uint8_t* b) {
#if defined(LED_FAMILY_TM1814)
  strip->SetPixelColor(i, RgbwColor(b[1], b[2], b[3], b[0]));        // sends W,R,G,B
#elif defined(LED_FAMILY_SK6812_RGBW) || defined(LED_FAMILY_WS2814)
  strip->SetPixelColor(i, RgbwColor(b[1], b[0], b[2], b[3]));        // sends G,R,B,W
#elif defined(LED_FAMILY_WS2805)
  strip->SetPixelColor(i, RgbwwColor(b[1], b[0], b[2], b[3], b[4])); // sends G,R,B,W1,W2
#elif defined(LED_FAMILY_APA102)
  strip->SetPixelColor(i, RgbColor(b[2], b[1], b[0]));               // sends B,G,R
#else
  strip->SetPixelColor(i, RgbColor(b[1], b[0], b[2]));               // sends G,R,B
#endif
}

static void ledOutputSetCount(int count) {
  if (strip && count == stripCount) return;
  if (strip) {                          // blank pixels that may fall off the end
    const uint8_t off[CH_COUNT] = {0};
    for (int i = 0; i < stripCount; i++) setWire(i, off);
    strip->Show();
    while (!strip->CanShow()) vTaskDelay(1);
    delete strip;
  }
#if defined(LED_FAMILY_APA102)
  strip = new Strip(count, CLOCK_PIN, DATA_PIN);
#else
  strip = new Strip(count, DATA_PIN);
#endif
  stripCount = count;
  strip->Begin();
#if defined(LED_FAMILY_TM1814)
  strip->SetPixelSettings(NeoTm1814Settings(190, 190, 190, 190));   // 19 mA per channel
#endif
}

// ovCount pixels at the start (physical order) are replaced by the status colour
// ovRgb (0..1), ignoring device brightness. The current limit still covers them.
static void ledOutputShow(const Frame& f, const char* order, float deviceScale,
                          int ovCount, const float* ovRgb) {
  if (!strip) return;
  int idx[CH_COUNT];
  for (int k = 0; k < LED_CHANNELS; k++) {
    switch (order[k]) {
      case 'R': idx[k] = CH_R; break;
      case 'G': idx[k] = CH_G; break;
      case 'B': idx[k] = CH_B; break;
      case 'W': idx[k] = CH_W; break;
      default:  idx[k] = CH_C; break;
    }
  }
  int n = f.count < stripCount ? f.count : stripCount;
  if (ovCount > n) ovCount = n;
  const float ovLogical[CH_COUNT] = {ovRgb[0], ovRgb[1], ovRgb[2], 0, 0};

  // current limit: scale colour draw into what is left after idle draw
  float sum = 0;
  for (int i = 0; i < n; i++)
    for (int k = 0; k < LED_CHANNELS; k++)
      sum += i < ovCount ? ovLogical[idx[k]] : f.px[i][idx[k]] * deviceScale;
  float draw = sum * MA_PER_CHANNEL;
  float budget = MAX_MILLIAMPS - MA_IDLE_PER_LED * n;
  if (budget < 0) budget = 0;
  float limit = draw > budget ? budget / draw : 1.0f;
  float scale = 255.0f * limit;
  float rounding = limit < 1.0f ? 0.0f : 0.5f;   // truncate while limiting

  for (int i = 0; i < n; i++) {
    uint8_t b[CH_COUNT] = {0};
    for (int k = 0; k < LED_CHANNELS; k++) {
      float v = i < ovCount ? ovLogical[idx[k]] : f.px[i][idx[k]] * deviceScale;
      b[k] = (uint8_t)(v * scale + rounding);
    }
    setWire(i, b);
  }
  strip->Show();
}

// =============================================================================
// 6. FILE STORAGE (LittleFS: effect, layout, state) AND SETTINGS (NVS)
// =============================================================================
static bool fsRead(const char* path, String& out) {
  if (!LittleFS.exists(path)) return false;
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  out = f.readString();
  f.close();
  return out.length() > 0;
}

static void fsWriteIfChanged(const char* path, const char* data, size_t len) {
  String old;
  if (fsRead(path, old) && old.length() == len && memcmp(old.c_str(), data, len) == 0) return;
  String tmp = String(path) + ".tmp";
  File f = LittleFS.open(tmp, "w");
  if (!f) return;
  size_t written = f.write((const uint8_t*)data, len);
  f.close();
  if (written == len) LittleFS.rename(tmp, path);      // replace in one step
  else LittleFS.remove(tmp);
}

static Preferences prefs;                       // namespace NVS_NAMESPACE, open for the whole run

static void prefPutIfChanged(const char* key, const String& value) {
  if (prefs.isKey(key) && prefs.getString(key, "") == value) return;
  prefs.putString(key, value);
}

// =============================================================================
// 7. CRYPTO AND HEX HELPERS (mbedtls). BEGIN-CRYPTO / END-CRYPTO is used by the host test.
// =============================================================================
// ---- BEGIN-CRYPTO ----
static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Decodes an even-length hex string. Returns false on bad characters or too long.
static bool hexDecode(const char* s, uint8_t* out, size_t maxBytes, size_t& n) {
  size_t len = strlen(s);
  if (len % 2 || len / 2 > maxBytes) return false;
  for (size_t i = 0; i < len; i += 2) {
    int a = hexVal(s[i]), b = hexVal(s[i + 1]);
    if (a < 0 || b < 0) return false;
    out[i / 2] = (uint8_t)(a * 16 + b);
  }
  n = len / 2;
  return true;
}

static void hexEncode(const uint8_t* in, size_t n, char* out) {    // lower case, adds '\0'
  static const char D[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = D[in[i] >> 4];
    out[i * 2 + 1] = D[in[i] & 15];
  }
  out[n * 2] = 0;
}

static bool isHex(const char* s, size_t len) {
  if (!s || strlen(s) != len) return false;
  for (size_t i = 0; i < len; i++)
    if (hexVal(s[i]) < 0) return false;
  return true;
}

// Compares in constant time (the length is not secret).
static bool ctEqual(const uint8_t* a, const uint8_t* b, size_t n) {
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
  return d == 0;
}

static bool hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t msgLen,
                       uint8_t out[32]) {
  const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  return info && mbedtls_md_hmac(info, key, keyLen, msg, msgLen, out) == 0;
}

// proof = HMAC-SHA256(key = code, message = nonceHex + anonceHex)
static bool pairProof(const char* code, const char* nonceHex, const char* anonceHex, uint8_t out[32]) {
  char msg[65];
  snprintf(msg, sizeof(msg), "%s%s", nonceHex, anonceHex);
  return hmacSha256((const uint8_t*)code, strlen(code), (const uint8_t*)msg, strlen(msg), out);
}

// K = HMAC-SHA256(key = code, message = "LEDKEY" + nonceHex + anonceHex)
static bool sessionKey(const char* code, const char* nonceHex, const char* anonceHex, uint8_t out[32]) {
  char msg[72];
  snprintf(msg, sizeof(msg), "LEDKEY%s%s", nonceHex, anonceHex);
  return hmacSha256((const uint8_t*)code, strlen(code), (const uint8_t*)msg, strlen(msg), out);
}

// AES-256-GCM, 12-byte IV, empty AAD, 16-byte tag. in/out may be empty (len 0).
static bool gcmDecrypt(const uint8_t key[32], const uint8_t iv[12], const uint8_t* in, size_t len,
                       const uint8_t tag[16], uint8_t* out) {
  static const uint8_t dummy[1] = {0};
  uint8_t scratch[1];
  mbedtls_gcm_context g;
  mbedtls_gcm_init(&g);
  bool ok = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, 256) == 0 &&
            mbedtls_gcm_auth_decrypt(&g, len, iv, 12, dummy, 0, tag, 16, len ? in : dummy,
                                     len ? out : scratch) == 0;
  mbedtls_gcm_free(&g);
  return ok;
}

static bool gcmEncrypt(const uint8_t key[32], const uint8_t iv[12], const uint8_t* in, size_t len,
                       uint8_t* out, uint8_t tag[16]) {
  static const uint8_t dummy[1] = {0};
  uint8_t scratch[1];
  mbedtls_gcm_context g;
  mbedtls_gcm_init(&g);
  bool ok = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, key, 256) == 0 &&
            mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, len, iv, 12, dummy, 0,
                                      len ? in : dummy, len ? out : scratch, 16, tag) == 0;
  mbedtls_gcm_free(&g);
  return ok;
}
// ---- END-CRYPTO ----

static void randomBytes(uint8_t* out, size_t n) {
  for (size_t i = 0; i < n; i += 4) {
    uint32_t r = esp_random();
    for (size_t k = 0; k < 4 && i + k < n; k++) out[i + k] = (uint8_t)(r >> (8 * k));
  }
}

// =============================================================================
// 8. SHARED STATE, STATUS LIGHT AND RENDER TASK
// =============================================================================
struct Status {
  bool on;
  uint8_t brightness;
  char colorOrder[6];
  Layout layout;
};

static SemaphoreHandle_t mutex;
static Effect* effect = nullptr;               // guarded by mutex
static Status state;                           // guarded by mutex
static uint32_t effectStart = 0;
static bool layoutDirty = true, effectDirty = true;
static String effectJson;                      // main task only
static bool saveEffect = false, saveLayout = false, saveState = false;
static uint32_t changedAt = 0;
static volatile uint32_t frames = 0;
static Frame* frame;                           // render task only, allocated once
static volatile bool txtDirty = false;         // mDNS "leds" record needs an update

struct Lock {
  Lock() { xSemaphoreTake(mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(mutex); }
};

static void touch(bool& flag) {
  flag = true;
  changedAt = millis();
}

// Status light on the first pixels: base colour breathes, flashes override it.
static volatile uint8_t statusBase = 0;        // 0 none, 1 blue (waiting), 2 yellow (connecting)
static volatile uint8_t flashColor = 0;        // 1 green, 2 red
static volatile uint32_t flashStart = 0, flashUntil = 0;

static void statusFlash(uint8_t colorId, int count) {
  flashColor = colorId;
  flashStart = millis();
  flashUntil = flashStart + (uint32_t)count * 2 * FLASH_STEP_MS;
}

static bool statusOverlay(float* rgb) {
  uint32_t now = millis();
  const float level = STATUS_BRIGHTNESS / 255.0f;
  rgb[0] = rgb[1] = rgb[2] = 0;
  if (flashUntil != 0 && (int32_t)(flashUntil - now) > 0) {
    if (((now - flashStart) / FLASH_STEP_MS & 1) == 0) {      // on phase
      if (flashColor == 1) rgb[1] = level;
      else rgb[0] = level;
    }
    return true;                                             // off phase shows black
  }
  uint8_t base = statusBase;
  if (!base) return false;
  float k = 0.5f - 0.5f * cosf(6.2831853f * (now % BREATH_PERIOD_MS) / BREATH_PERIOD_MS);
  k = (0.1f + 0.9f * k) * level;
  if (base == 1) rgb[2] = k;
  else { rgb[0] = k; rgb[1] = k * 0.7f; }
  return true;
}

static Status appStatus() {
  Lock lock;
  return state;
}

static bool appSetEffect(const char* json, size_t len, char* err, size_t errLen) {
  Effect* next = parseEffect(json, len, err, errLen);  // outside the lock
  if (!next) return false;                             // old effect keeps running
  Effect* old;
  {
    Lock lock;
    old = effect;
    effect = next;
    effectStart = millis();
    effectDirty = true;
  }
  delete old;
  effectJson = String(json);
  touch(saveEffect);
  return true;
}

static bool appSetLayout(const char* json, size_t len, char* err, size_t errLen) {
  Status s = appStatus();
  if (!parseLayout(json, len, s.layout, s.colorOrder, err, errLen)) return false;
  {
    Lock lock;
    state.layout = s.layout;
    memcpy(state.colorOrder, s.colorOrder, sizeof(state.colorOrder));
    layoutDirty = true;
  }
  touch(saveLayout);
  txtDirty = true;
  return true;
}

static void appSetPower(bool on, uint8_t brightness) {
  {
    Lock lock;
    state.on = on;
    state.brightness = brightness;
  }
  touch(saveState);
}

static void renderTask(void*) {
  TickType_t wake = xTaskGetTickCount();
  for (;;) {
    int count;
    {
      Lock lock;
      count = state.layout.count;
    }
    ledOutputSetCount(count);          // allocates only when the layout changes

    char order[6];
    float scale;
    uint32_t period;
    {
      Lock lock;
      if (layoutDirty) {
        rendererSetLayout(state.layout);
        layoutDirty = false;
      }
      if (effectDirty) {
        rendererReset();
        effectDirty = false;
      }
      uint32_t now = millis();
      rendererRender(*effect, now - effectStart, now, *frame);
      memcpy(order, state.colorOrder, sizeof(order));
      scale = state.on ? state.brightness / 255.0f : 0.0f;
      period = 1000 / effect->fps;
    }
    float ov[3];
    bool ovOn = statusOverlay(ov);
    ledOutputShow(*frame, order, scale, ovOn ? STATUS_PIXELS : 0, ov);
    frames++;

    TickType_t ticks = pdMS_TO_TICKS(period);
    if (xTaskGetTickCount() - wake >= ticks) {   // overrun: yield, then resync
      vTaskDelay(pdMS_TO_TICKS(5));
      wake = xTaskGetTickCount();
    } else {
      vTaskDelayUntil(&wake, ticks);
    }
  }
}

// =============================================================================
// 9. DEVICE IDENTITY AND WI-FI STATION
// =============================================================================
static const char DEFAULT_EFFECT[] =
    "{\"blocked\":false,\"name\":\"Warm White\",\"brightness\":60,"
    "\"layers\":[{\"type\":\"solid\",\"palette\":[\"#FFB46B\"],\"speed\":0}]}";

static char devId[13];                         // 12 hex chars from the MAC
static char bleName[24];                       // LED-Engine-XXXX
static char mdnsHost[32];                      // led-engine-xxxx
static String staSsid, staPass;                // saved Wi-Fi (never printed)
static char deviceKey[33] = "";                // 32 hex chars, empty = not paired
static volatile uint8_t lastDiscReason = 0;
static bool mdnsUp = false;

static bool hasCreds() { return staSsid.length() > 0; }
static bool isPaired() { return deviceKey[0] != 0; }

static void initIdentity() {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(devId, sizeof(devId), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  snprintf(bleName, sizeof(bleName), BLE_NAME_PREFIX "%02X%02X", mac[4], mac[5]);
  snprintf(mdnsHost, sizeof(mdnsHost), MDNS_PREFIX "%02x%02x", mac[4], mac[5]);
}

enum JoinResult { J_OK, J_WRONG_PASSWORD, J_NOT_FOUND, J_TIMEOUT, J_OTHER };

// Blocks up to timeoutMs. The render task keeps running. Only the 2.4 GHz band is
// available on the ESP32, so 5 GHz networks are never seen or joined.
static JoinResult wifiTry(const char* ssid, const char* pass, uint32_t timeoutMs) {
  lastDiscReason = 0;
  WiFi.disconnect();
  delay(100);
  WiFi.begin(ssid, (pass && *pass) ? pass : nullptr);
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (WiFi.status() == WL_CONNECTED) return J_OK;
    uint8_t r = lastDiscReason;
    if (r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
        r == WIFI_REASON_HANDSHAKE_TIMEOUT || r == WIFI_REASON_MIC_FAILURE)
      return J_WRONG_PASSWORD;
    if (r == WIFI_REASON_NO_AP_FOUND && millis() - t0 > 8000) return J_NOT_FOUND;
    delay(100);
  }
  uint8_t r = lastDiscReason;
  if (r == WIFI_REASON_NO_AP_FOUND) return J_NOT_FOUND;
  return r == 0 ? J_TIMEOUT : J_OTHER;
}

static const char* joinReason(JoinResult r) {
  switch (r) {
    case J_WRONG_PASSWORD: return "wrong_password";
    case J_NOT_FOUND:      return "network_not_found";
    case J_TIMEOUT:        return "timeout";
    default:               return "other";
  }
}

// mDNS: the Arduino ESPmDNS wrapper crashed in addServiceTxt ("free() target pointer is
// outside heap areas"), so services and TXT records go straight to the ESP-IDF mDNS API.
// The IDF copies every string, so literals and stack buffers are safe to pass.
static void mdnsServices() {
  char leds[12], proto[12];
  snprintf(leds, sizeof(leds), "%d", appStatus().layout.count);
  snprintf(proto, sizeof(proto), "%d", PROTO_VERSION);
  mdns_txt_item_t txt[6];
  txt[0].key = "id";     txt[0].value = devId;
  txt[1].key = "fw";     txt[1].value = FW_VERSION;
  txt[2].key = "model";  txt[2].value = LED_MODEL;
  txt[3].key = "leds";   txt[3].value = leds;
  txt[4].key = "proto";  txt[4].value = proto;
  txt[5].key = "paired"; txt[5].value = isPaired() ? "1" : "0";
  mdns_service_remove("_ledengine", "_tcp");   // replace, so changed records are re-announced
  mdns_service_remove("_http", "_tcp");
  mdns_service_add(nullptr, "_ledengine", "_tcp", HTTP_PORT, txt, 6);
  mdns_service_add(nullptr, "_http", "_tcp", HTTP_PORT, nullptr, 0);
}

static void mdnsTxt() { mdnsServices(); }

// Starts (or restarts) mDNS: led-engine-xxxx.local, _ledengine._tcp and _http._tcp.
static void mdnsStart() {
  if (mdnsUp) MDNS.end();
  mdnsUp = MDNS.begin(mdnsHost);
  if (!mdnsUp) return;
  mdnsServices();
}

// =============================================================================
// 10. BLUETOOTH SETUP MODE
// =============================================================================
static bool setupActive = false, bleUp = false;
static uint32_t lastClientMs = 0, nextRetryMs = 0, retryStartMs = 0;
static bool retrying = false, joinBusy = false, retryWon = false;
static char pairCode[7] = "";
static int wrongAttempts = 0;

static NimBLEServer* bleServer = nullptr;
static NimBLECharacteristic* evtChar = nullptr;

// Set by BLE callbacks (NimBLE task), handled by loop().
static volatile bool clientUp = false, evConn = false, evDisc = false, evSub = false;
static volatile uint16_t connHandle = 0, bleMtu = 23;
static char rxBuf[BLE_MAX_MSG + 1];
static size_t rxLen = 0;
static bool rxOverflow = false;
static char msgBuf[BLE_MAX_MSG + 1];
static volatile bool msgReady = false, msgDropped = false;

// Pairing state (loop task only)
static bool helloSent = false, paired = false, ackFlag = false;
static char nonceHex[33] = "", anonceHex[33] = "";
static uint8_t sessionK[32];

static void printCode() { Serial.printf("PAIRING CODE: %s\n", pairCode); }

static void newPairCode() {
  snprintf(pairCode, sizeof(pairCode), "%06u", (unsigned)(esp_random() % 1000000u));
  wrongAttempts = 0;
  printCode();
}

class BleServerCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& ci) override {
    rxLen = 0;
    rxOverflow = false;
    msgReady = false;
    connHandle = ci.getConnHandle();
    bleMtu = 23;
    clientUp = true;
    evConn = true;
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int) override {
    clientUp = false;
    evDisc = true;
  }
  void onMTUChange(uint16_t mtu, NimBLEConnInfo&) override { bleMtu = mtu; }
};

class BleCmdCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override {
    const NimBLEAttValue& v = c->getValue();
    const uint8_t* d = v.data();
    for (size_t i = 0; i < v.size(); i++) {
      char ch = (char)d[i];
      if (ch == '\n') {
        if (rxOverflow) msgDropped = true;
        else if (rxLen > 0) {
          if (msgReady) msgDropped = true;
          else {
            memcpy(msgBuf, rxBuf, rxLen);
            msgBuf[rxLen] = 0;
            msgReady = true;
          }
        }
        rxLen = 0;
        rxOverflow = false;
      } else if (ch != '\r') {
        if (rxLen < BLE_MAX_MSG) rxBuf[rxLen++] = ch;
        else rxOverflow = true;
      }
    }
  }
};

class BleEvtCb : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo&, uint16_t subValue) override {
    if (subValue & 1) evSub = true;
  }
};

static BleServerCb serverCb;
static BleCmdCb cmdCb;
static BleEvtCb evtCb;

// Sends text in chunks of (MTU - 3) bytes.
static bool bleSendText(const char* p, size_t len) {
  if (!bleUp || !clientUp || !evtChar) return false;
  size_t chunk = bleMtu > 23 ? bleMtu - 3 : 20;
  for (size_t off = 0; off < len;) {
    size_t n = len - off < chunk ? len - off : chunk;
    bool ok = false;
    for (int tries = 0; tries < 10 && clientUp; tries++) {
      evtChar->setValue((const uint8_t*)p + off, n);
      ok = evtChar->notify();
      if (ok) break;
      delay(20);
    }
    if (!ok) return false;
    off += n;
    delay(6);
  }
  return true;
}

static bool bleSendDoc(JsonDocument& doc) {
  String out;
  serializeJson(doc, out);
  out += '\n';
  return bleSendText(out.c_str(), out.length());
}

static void bleEvt(const char* name) {
  JsonDocument doc;
  doc["evt"] = name;
  bleSendDoc(doc);
}

static void bleError() {
  JsonDocument doc;
  doc["evt"] = "error";
  doc["reason"] = "bad_command";
  bleSendDoc(doc);
}

static void bleResetPairing() {
  paired = false;
  helloSent = false;
  ackFlag = false;
  memset(sessionK, 0, sizeof(sessionK));
  nonceHex[0] = anonceHex[0] = 0;
}

static void bleSendHello() {
  uint8_t n[16];
  randomBytes(n, sizeof(n));
  hexEncode(n, sizeof(n), nonceHex);
  paired = false;
  JsonDocument doc;
  doc["evt"] = "hello";
  doc["proto"] = PROTO_VERSION;
  doc["id"] = devId;
  doc["name"] = bleName;
  doc["fw"] = FW_VERSION;
  doc["nonce"] = nonceHex;
  helloSent = bleSendDoc(doc);
}

// The NimBLE stack is created once and kept loaded. NimBLEDevice::deinit(true) crashed
// ("free() target pointer is outside heap areas") when called right after a join, so
// leaving setup mode only stops advertising and drops the phone. Entering setup mode
// again just restarts advertising.
static bool bleReady = false;

static void bleStart() {
  if (!bleReady) {
    NimBLEDevice::init(bleName);
    NimBLEDevice::setMTU(BLE_MTU);
    bleServer = NimBLEDevice::createServer();
    bleServer->setCallbacks(&serverCb);
    NimBLEService* svc = bleServer->createService(BLE_SERVICE_UUID);
    NimBLECharacteristic* cmd = svc->createCharacteristic(BLE_CMD_UUID, NIMBLE_PROPERTY::WRITE);
    cmd->setCallbacks(&cmdCb);
    evtChar = svc->createCharacteristic(BLE_EVT_UUID, NIMBLE_PROPERTY::NOTIFY);
    evtChar->setCallbacks(&evtCb);
    bleServer->start();   // NimBLE 2.x: services start with the server
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->setName(bleName);
    adv->addServiceUUID(BLE_SERVICE_UUID);
    adv->enableScanResponse(true);
    bleReady = true;
  }
  clientUp = false;
  evConn = evDisc = evSub = false;
  bleResetPairing();
  NimBLEDevice::getAdvertising()->start();
  bleUp = true;
}

static void bleStop() {
  if (!bleUp) return;
  bleUp = false;                               // bleTick() now ignores events
  NimBLEDevice::getAdvertising()->stop();
  if (clientUp && bleServer) bleServer->disconnect(connHandle);
  clientUp = false;
  Serial.printf("Bluetooth setup off, free heap %u\n", (unsigned)ESP.getFreeHeap());
}

static void stopSetup() {
  bleStop();
  setupActive = false;
  retrying = false;
  statusBase = 0;
}

// Setup mode: Bluetooth advertising, status light, background retry of saved Wi-Fi.
static void enterSetup() {
  if (setupActive && bleUp) {                  // already running: restart the idle timer
    lastClientMs = millis();
    return;
  }
  setupActive = true;
  retrying = false;
  joinBusy = false;
  lastClientMs = millis();
  nextRetryMs = millis() + SETUP_RETRY_MS;
  newPairCode();
  bleStart();
  statusBase = 1;
  Serial.printf("Setup mode: advertising as %s, free heap %u\n", bleName, (unsigned)ESP.getFreeHeap());
}

struct Net {
  char ssid[33];
  int8_t rssi;
  bool sec;
};

static void bleScan() {
  int n = WiFi.scanNetworks(false, false);     // blocking, hidden networks excluded
  std::vector<Net> nets;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0 || s.length() > 32) continue;
    int rssi = WiFi.RSSI(i);
    bool dup = false;
    for (Net& e : nets)
      if (s == e.ssid) {
        dup = true;
        if (rssi > e.rssi) e.rssi = (int8_t)rssi;
      }
    if (dup) continue;
    Net e;
    snprintf(e.ssid, sizeof(e.ssid), "%s", s.c_str());
    e.rssi = (int8_t)rssi;
    e.sec = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    nets.push_back(e);
  }
  WiFi.scanDelete();
  for (size_t a = 1; a < nets.size(); a++)     // strongest first
    for (size_t b = a; b > 0 && nets[b].rssi > nets[b - 1].rssi; b--) {
      Net t = nets[b]; nets[b] = nets[b - 1]; nets[b - 1] = t;
    }
  if (nets.size() > MAX_SCAN_NETS) nets.resize(MAX_SCAN_NETS);

  JsonDocument whole;
  whole["evt"] = "wifi_list";
  JsonArray arr = whole["nets"].to<JsonArray>();
  for (Net& e : nets) {
    JsonObject o = arr.add<JsonObject>();
    o["ssid"] = e.ssid;
    o["rssi"] = e.rssi;
    o["sec"] = e.sec;
  }
  if (measureJson(whole) + 1 <= 1800) {
    bleSendDoc(whole);
    return;
  }
  const size_t PER_PART = 6;                   // parts are numbered from 1
  size_t parts = (nets.size() + PER_PART - 1) / PER_PART;
  for (size_t p = 0; p < parts; p++) {
    JsonDocument doc;
    doc["evt"] = "wifi_list";
    doc["part"] = (int)p + 1;
    doc["parts"] = (int)parts;
    JsonArray a = doc["nets"].to<JsonArray>();
    for (size_t i = p * PER_PART; i < nets.size() && i < (p + 1) * PER_PART; i++) {
      JsonObject o = a.add<JsonObject>();
      o["ssid"] = nets[i].ssid;
      o["rssi"] = nets[i].rssi;
      o["sec"] = nets[i].sec;
    }
    if (!bleSendDoc(doc)) return;
  }
}

static void bleHandleLine(const String& line, bool lite);

static void bleDrain(bool lite) {
  if (msgDropped) {
    msgDropped = false;
    bleError();
  }
  if (msgReady) {
    String line(msgBuf);
    msgReady = false;
    bleHandleLine(line, lite);
  }
}

static void doJoin(const char* ssid, const char* pass, const uint8_t* K) {
  joinBusy = true;
  retrying = false;
  statusBase = 2;                              // yellow
  bleEvt("joining");
  JoinResult r = wifiTry(ssid, pass, JOIN_TIMEOUT_MS);
  Serial.printf("Wi-Fi join result %d\n", (int)r);
  if (r != J_OK) {
    WiFi.disconnect();
    statusBase = 1;
    statusFlash(2, 2);                         // red
    JsonDocument doc;
    doc["evt"] = "join_failed";
    doc["reason"] = joinReason(r);
    bleSendDoc(doc);
    nextRetryMs = millis() + SETUP_RETRY_MS;
    joinBusy = false;
    return;
  }
  if (!clientUp) {                             // nobody left to receive the device key
    WiFi.disconnect();
    statusBase = 1;
    joinBusy = false;
    return;
  }

  uint8_t keyRaw[16], iv[12], ct[16], tag[16];
  char newKey[33], ivHex[25], ctHex[33], tagHex[33];
  randomBytes(keyRaw, sizeof(keyRaw));
  hexEncode(keyRaw, sizeof(keyRaw), newKey);
  randomBytes(iv, sizeof(iv));
  if (!gcmEncrypt(K, iv, keyRaw, sizeof(keyRaw), ct, tag)) {
    WiFi.disconnect();
    JsonDocument doc;
    doc["evt"] = "join_failed";
    doc["reason"] = "other";
    bleSendDoc(doc);
    statusBase = 1;
    joinBusy = false;
    return;
  }
  hexEncode(iv, sizeof(iv), ivHex);
  hexEncode(ct, sizeof(ct), ctHex);
  hexEncode(tag, sizeof(tag), tagHex);
  char host[48];
  snprintf(host, sizeof(host), "%s.local", mdnsHost);
  JsonDocument doc;
  doc["evt"] = "joined";
  doc["ip"] = WiFi.localIP().toString();
  doc["host"] = host;
  doc["iv"] = ivHex;
  doc["key"] = ctHex;
  doc["tag"] = tagHex;
  bleSendDoc(doc);

  ackFlag = false;
  uint32_t t0 = millis();
  while (!ackFlag && millis() - t0 < ACK_WAIT_MS && clientUp) {
    bleDrain(true);
    delay(20);
  }

  staSsid = ssid;
  staPass = pass ? pass : "";
  strcpy(deviceKey, newKey);
  prefPutIfChanged("ssid", staSsid);
  prefPutIfChanged("pass", staPass);
  prefPutIfChanged("key", String(deviceKey));
  statusFlash(1, 1);                           // green
  Serial.println("Wi-Fi saved, starting mDNS");
  mdnsStart();
  Serial.println("mDNS started, leaving setup mode");
  delay(100);
  joinBusy = false;
  stopSetup();
  memset(newKey, 0, sizeof(newKey));
}

static void bleHandleLine(const String& line, bool lite) {
  JsonDocument doc;
  if (deserializeJson(doc, line) || !doc.is<JsonObject>()) return bleError();
  const char* cmd = doc["cmd"].as<const char*>();
  if (!cmd) return bleError();

  if (strcmp(cmd, "pair") == 0) {
    const char* an = doc["anonce"].as<const char*>();
    const char* pr = doc["proof"].as<const char*>();
    if (lite || paired || !helloSent || !isHex(an, 32) || !isHex(pr, 64)) return bleError();
    uint8_t want[32], got[32];
    size_t n = 0;
    if (!pairProof(pairCode, nonceHex, an, want) || !hexDecode(pr, got, 32, n)) return bleError();
    if (ctEqual(want, got, 32)) {
      strcpy(anonceHex, an);
      if (!sessionKey(pairCode, nonceHex, anonceHex, sessionK)) return bleError();
      paired = true;
      bleEvt("paired");
      return;
    }
    wrongAttempts++;
    int left = PAIR_MAX_ATTEMPTS - wrongAttempts;
    JsonDocument r;
    r["evt"] = "pair_failed";
    r["left"] = left < 0 ? 0 : left;
    bleSendDoc(r);
    if (left <= 0) {                           // lock out: drop the client, new code
      delay(150);
      if (bleServer) bleServer->disconnect(connHandle);
      newPairCode();
    }
    return;
  }

  if (!paired) return bleError();              // nothing but "pair" before pairing

  if (strcmp(cmd, "ping") == 0) return bleEvt("pong");
  if (strcmp(cmd, "ack") == 0) {
    ackFlag = true;
    return;
  }
  if (lite) return bleError();

  if (strcmp(cmd, "wifi_scan") == 0) return bleScan();

  if (strcmp(cmd, "wifi_join") == 0) {
    const char* ssid = doc["ssid"].as<const char*>();
    const char* ivH = doc["iv"].as<const char*>();
    const char* pwH = doc["pw"].as<const char*>();
    const char* tagH = doc["tag"].as<const char*>();
    if (!ssid || !*ssid || strlen(ssid) > 32 || !isHex(ivH, 24) || !pwH || !isHex(tagH, 32))
      return bleError();
    uint8_t iv[12], tag[16], ct[64], pt[65];
    size_t n = 0, ivn = 0, tn = 0;
    if (!hexDecode(ivH, iv, 12, ivn) || !hexDecode(tagH, tag, 16, tn) ||
        !hexDecode(pwH, ct, 64, n))
      return bleError();
    if (!gcmDecrypt(sessionK, iv, ct, n, tag, pt)) {   // wrong key or damaged data
      JsonDocument r;
      r["evt"] = "join_failed";
      r["reason"] = "other";
      bleSendDoc(r);
      return;
    }
    pt[n] = 0;
    doJoin(ssid, (const char*)pt, sessionK);
    memset(pt, 0, sizeof(pt));
    return;
  }
  bleError();
}

// Runs every loop pass while Bluetooth is on.
static void bleTick() {
  if (!bleUp) return;
  uint32_t now = millis();
  if (evDisc) {
    evDisc = false;
    bleResetPairing();
    if (!clientUp && bleServer) NimBLEDevice::getAdvertising()->start();   // keep advertising
    lastClientMs = now;
  }
  if (evConn) {
    evConn = false;
    bleResetPairing();
    lastClientMs = now;
    printCode();
  }
  if (evSub) {
    evSub = false;
    bleSendHello();
  }
  if (clientUp) lastClientMs = now;
  bleDrain(false);
}

// Background retry of the saved network (paused while a client is connected).
static void retryTick() {
  uint32_t now = millis();
  if (!hasCreds() || joinBusy) return;
  if (clientUp) {
    if (retrying) {
      WiFi.disconnect();
      retrying = false;
    }
    return;
  }
  if (!retrying) {
    if (WiFi.status() == WL_CONNECTED || now < nextRetryMs) return;
    WiFi.begin(staSsid.c_str(), staPass.length() ? staPass.c_str() : nullptr);
    retrying = true;
    retryStartMs = now;
    statusBase = 2;
  } else if (WiFi.status() == WL_CONNECTED) {
    retrying = false;
    retryWon = true;
  } else if (now - retryStartMs > STA_CONNECT_TIMEOUT_MS) {
    WiFi.disconnect();
    retrying = false;
    nextRetryMs = now + SETUP_RETRY_MS;
    statusBase = 1;
  }
}

static void setupTick() {
  if (!setupActive) return;
  bleTick();
  retryTick();
  if (retryWon) {
    retryWon = false;
    statusFlash(1, 1);
    mdnsStart();
    stopSetup();
    Serial.println("Connected to the saved network, setup mode ended");
    return;
  }
  if (!clientUp && !joinBusy && millis() - lastClientMs > BLE_SETUP_TIMEOUT_MS) {
    Serial.println("Setup mode timed out. Hold the button 3 s to start it again");
    stopSetup();
  }
}

// =============================================================================
// 11. HTTP API (every endpoint except GET /api/info and the test page needs the key)
// =============================================================================
static WebServer server(HTTP_PORT);
static char body[MAX_BODY_BYTES + 1];
static size_t bodyLen = 0;
static bool tooLarge = false, gotRaw = false;

static const char PAGE[] PROGMEM = R"HTML(<!doctype html><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>LED Engine</title>
<style>body{font:16px sans-serif;max-width:34em;margin:1em auto;padding:0 1em}
textarea,input[type=text]{width:100%;box-sizing:border-box}textarea{height:14em}button,input{font-size:1em;margin:.3em 0}</style>
<h2>LED Engine</h2>
<input id="k" type="text" placeholder="Device key (32 hex characters)">
<button onclick="power({on:true})">On</button> <button onclick="power({on:false})">Off</button><br>
Brightness <input id="b" type="range" min="0" max="255" onchange="power({brightness:+this.value})">
<textarea id="j" placeholder="Paste effect JSON"></textarea>
<button onclick="send('/api/effect',j.value)">Send effect</button><pre id="o"></pre>
<script>
k.value=sessionStorage.getItem('k')||'';k.onchange=()=>sessionStorage.setItem('k',k.value);
const H=()=>({'Content-Type':'application/json','X-Device-Key':k.value});
async function send(u,d){const r=await fetch(u,{method:'POST',headers:H(),body:d});o.textContent=await r.text()}
function power(x){send('/api/power',JSON.stringify(x))}
fetch('/api/info',{headers:H()}).then(r=>r.json()).then(i=>{if(i.brightness!==undefined)b.value=i.brightness;o.textContent=JSON.stringify(i)})
fetch('/api/effect',{headers:H()}).then(r=>r.ok?r.text():'').then(t=>j.value=t)
</script>)HTML";

static void sendError(int code, const char* reason) {
  JsonDocument doc;
  doc["ok"] = false;
  doc["error"] = reason;
  String out;
  serializeJson(doc, out);
  server.send(code, "application/json", out);
}

static void sendOk() { server.send(200, "application/json", "{\"ok\":true}"); }

static bool authorized() {
  String k = server.header("X-Device-Key");
  if (!isPaired() || k.length() != 32) return false;
  uint8_t a[32], b[32];
  for (int i = 0; i < 32; i++) {
    char c = k[i];
    a[i] = (uint8_t)((c >= 'A' && c <= 'F') ? c + 32 : c);
    b[i] = (uint8_t)deviceKey[i];
  }
  return ctEqual(a, b, 32);
}

static bool requireKey() {
  if (authorized()) return true;
  gotRaw = false;
  sendError(401, "unauthorized");
  return false;
}

// Streams a POST body into a fixed buffer so large bodies never reach the heap.
static void collectBody() {
  if (server.header("Content-Type").startsWith("multipart/")) return;
  HTTPRaw& raw = server.raw();
  if (raw.status == RAW_START) {
    bodyLen = 0;
    tooLarge = false;
    gotRaw = true;
  } else if (raw.status == RAW_WRITE) {
    if (bodyLen + raw.currentSize > MAX_BODY_BYTES) tooLarge = true;
    else {
      memcpy(body + bodyLen, raw.buf, raw.currentSize);
      bodyLen += raw.currentSize;
    }
  }
}

// Leaves the request body in body/bodyLen, or replies with an error.
static bool takeBody() {
  bool raw = gotRaw;
  gotRaw = false;
  if (!raw) {
    const String plain = server.arg("plain");
    tooLarge = plain.length() > MAX_BODY_BYTES;
    bodyLen = tooLarge ? 0 : plain.length();
    memcpy(body, plain.c_str(), bodyLen);
  }
  if (tooLarge) {
    sendError(413, "body larger than 8 KB");
    return false;
  }
  if (bodyLen == 0) {
    sendError(400, "empty body");
    return false;
  }
  body[bodyLen] = 0;
  return true;
}

static void getInfo() {
  JsonDocument doc;
  doc["name"] = bleName;
  doc["id"] = devId;
  doc["fw"] = FW_VERSION;
  doc["led_model"] = LED_MODEL;
  doc["proto"] = PROTO_VERSION;
  doc["paired"] = isPaired() ? 1 : 0;
  if (authorized()) {
    Status s = appStatus();
    doc["color_order"] = s.colorOrder;
    doc["max_leds"] = MAX_LEDS;
    doc["free_heap"] = ESP.getFreeHeap();
    doc["on"] = s.on;
    doc["brightness"] = s.brightness;
  }
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

static void getLayout() {
  if (!requireKey()) return;
  Status s = appStatus();
  char buf[600];
  serializeLayout(s.layout, s.colorOrder, buf, sizeof(buf));
  server.send(200, "application/json", buf);
}

static void postLayout() {
  if (!requireKey() || !takeBody()) return;
  char err[96];
  if (appSetLayout(body, bodyLen, err, sizeof(err))) sendOk();
  else sendError(400, err);
}

static void getEffect() {
  if (!requireKey()) return;
  server.send(200, "application/json", effectJson);
}

static void postEffect() {
  if (!requireKey() || !takeBody()) return;
  char err[96];
  if (appSetEffect(body, bodyLen, err, sizeof(err))) sendOk();
  else sendError(400, err);
}

static void postPower() {
  if (!requireKey() || !takeBody()) return;
  JsonDocument doc;
  if (deserializeJson(doc, (const char*)body, bodyLen) || !doc.is<JsonObject>())
    return sendError(400, "invalid JSON");
  Status s = appStatus();
  JsonVariant on = doc["on"], br = doc["brightness"];
  if (on.isNull() && br.isNull()) return sendError(400, "send \"on\" or \"brightness\"");
  if (!on.isNull() && !on.is<bool>()) return sendError(400, "\"on\" must be true or false");
  if (!br.isNull() && (!br.is<int>() || br.as<int>() < 0 || br.as<int>() > 255))
    return sendError(400, "brightness must be 0 to 255");
  appSetPower(on.isNull() ? s.on : on.as<bool>(),
              br.isNull() ? s.brightness : (uint8_t)br.as<int>());
  sendOk();
}

// Solid colour effect for the home screen widgets. Replaces the effect and is saved.
static void postColor() {
  if (!requireKey() || !takeBody()) return;
  JsonDocument doc;
  if (deserializeJson(doc, (const char*)body, bodyLen) || !doc.is<JsonObject>())
    return sendError(400, "invalid JSON");
  const char* names[3] = {"r", "g", "b"};
  int v[3];
  for (int i = 0; i < 3; i++) {
    JsonVariant x = doc[names[i]];
    if (!x.is<int>() || x.as<int>() < 0 || x.as<int>() > 255)
      return sendError(400, "r, g and b must be 0 to 255");
    v[i] = x.as<int>();
  }
  int w = 0;
  if (!doc["w"].isNull()) {
    if (!doc["w"].is<int>() || doc["w"].as<int>() < 0 || doc["w"].as<int>() > 255)
      return sendError(400, "w must be 0 to 255");
    w = doc["w"].as<int>();
  }
  char json[256];
  int n = snprintf(json, sizeof(json),
                   "{\"blocked\":false,\"name\":\"Color\",\"brightness\":255,\"layers\":"
                   "[{\"type\":\"solid\",\"palette\":[\"#%02X%02X%02X\"],\"speed\":0,"
                   "\"params\":{\"w\":%d}}]}",
                   v[0], v[1], v[2], w);
  char err[96];
  if (appSetEffect(json, n, err, sizeof(err))) sendOk();
  else sendError(400, err);
}

// Erases the saved Wi-Fi and the device key, then restarts into setup mode.
static void postWifiReset() {
  if (!requireKey()) return;
  sendOk();
  delay(300);
  prefs.remove("ssid");
  prefs.remove("pass");
  prefs.remove("key");
  ESP.restart();
}

static void apiBegin() {
  static const char* headers[] = {"Content-Type", "X-Device-Key"};
  server.collectHeaders(headers, 2);
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", PAGE); });
  server.on("/api/info", HTTP_GET, getInfo);
  server.on("/api/layout", HTTP_GET, getLayout);
  server.on("/api/layout", HTTP_POST, postLayout, collectBody);
  server.on("/api/effect", HTTP_GET, getEffect);
  server.on("/api/effect", HTTP_POST, postEffect, collectBody);
  server.on("/api/power", HTTP_POST, postPower, collectBody);
  server.on("/api/color", HTTP_POST, postColor, collectBody);
  server.on("/api/wifi/reset", HTTP_POST, postWifiReset);
  server.onNotFound([]() { sendError(404, "not found"); });
  server.begin();
}

// =============================================================================
// 12. BUTTON, FACTORY RESET, STORAGE FLUSH, SETUP AND LOOP
// =============================================================================
static void factoryReset() {
  Serial.println("Factory reset");
  statusBase = 0;
  statusFlash(2, 3);                           // red, 3 flashes
  delay(6 * FLASH_STEP_MS + 200);
  prefs.clear();
  const char* files[] = {"/effect.json", "/layout.json", "/state.txt", "/effect.json.tmp",
                         "/layout.json.tmp", "/state.txt.tmp"};
  for (const char* f : files) LittleFS.remove(f);
  ESP.restart();
}

static void buttonTick() {
  static uint32_t downAt = 0;
  static bool down = false, hinted = false, resetDone = false;
  bool pressed = digitalRead(BUTTON_PIN) == LOW;
  uint32_t now = millis();
  if (pressed && !down) {
    down = true;
    downAt = now;
    hinted = resetDone = false;
  } else if (pressed) {
    uint32_t held = now - downAt;
    if (!hinted && held >= BTN_SETUP_MS) {
      hinted = true;
      Serial.println("Release now for setup mode, keep holding for factory reset");
    }
    if (!resetDone && held >= BTN_RESET_MS) {
      resetDone = true;
      factoryReset();
    }
  } else if (down) {
    down = false;
    if (!resetDone && now - downAt >= BTN_SETUP_MS) enterSetup();
  }
}

static void flushStorage() {
  if (!(saveEffect || saveLayout || saveState) || millis() - changedAt < SAVE_DEBOUNCE_MS) return;
  Status s = appStatus();
  if (saveEffect) fsWriteIfChanged("/effect.json", effectJson.c_str(), effectJson.length());
  if (saveLayout) {
    char buf[600];
    size_t n = serializeLayout(s.layout, s.colorOrder, buf, sizeof(buf));
    fsWriteIfChanged("/layout.json", buf, n);
  }
  if (saveState) {
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%d %d", s.on ? 1 : 0, s.brightness);
    fsWriteIfChanged("/state.txt", buf, n);
  }
  saveEffect = saveLayout = saveState = false;
}

static void restore() {
  state.on = true;
  state.brightness = DEFAULT_DEVICE_BRIGHTNESS;
  strcpy(state.colorOrder, DEFAULT_COLOR_ORDER);
  state.layout.count = DEFAULT_LED_COUNT;

  char err[96];
  String s;
  if (fsRead("/layout.json", s) &&
      !parseLayout(s.c_str(), s.length(), state.layout, state.colorOrder, err, sizeof(err)))
    Serial.printf("Saved layout ignored: %s\n", err);
  if (fsRead("/state.txt", s)) {
    int on = 1, br = DEFAULT_DEVICE_BRIGHTNESS;
    if (sscanf(s.c_str(), "%d %d", &on, &br) == 2) {
      state.on = on != 0;
      state.brightness = (uint8_t)constrain(br, 0, 255);
    }
  }
  if (fsRead("/effect.json", s)) {
    effect = parseEffect(s.c_str(), s.length(), err, sizeof(err));
    if (effect) effectJson = s;
    else Serial.printf("Saved effect ignored: %s\n", err);
  }
  if (!effect) {
    effect = parseEffect(DEFAULT_EFFECT, strlen(DEFAULT_EFFECT), err, sizeof(err));
    effectJson = DEFAULT_EFFECT;
  }
  configASSERT(effect);
}

static void onWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
    lastDiscReason = info.wifi_sta_disconnected.reason;
}

static void begin() {
  Serial.begin(115200);
  delay(200);
  initIdentity();
  pinMode(BUTTON_PIN, INPUT_PULLUP);
#if STATUS_LED_PIN >= 0
  pinMode(STATUS_LED_PIN, OUTPUT);
#endif
  mutex = xSemaphoreCreateMutex();
  if (!LittleFS.begin(true)) Serial.println("LittleFS failed, settings will not be saved");
  prefs.begin(NVS_NAMESPACE, false);
  frame = new (std::nothrow) Frame();
  bool ready = frame && rendererInit();
  configASSERT(ready);
  restore();
  effectStart = millis();

  staSsid = prefs.getString("ssid", "");
  staPass = prefs.getString("pass", "");
  String key = prefs.getString("key", "");
  if (isHex(key.c_str(), 32)) strcpy(deviceKey, key.c_str());

  xTaskCreatePinnedToCore(renderTask, "render", 8192, nullptr, 2, nullptr, 1);

  WiFi.persistent(false);                      // credentials live in our own NVS keys
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(mdnsHost);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(onWifiEvent);
  apiBegin();

  if (hasCreds()) {
    statusBase = 2;
    JoinResult r = wifiTry(staSsid.c_str(), staPass.c_str(), STA_CONNECT_TIMEOUT_MS);
    statusBase = 0;
    Serial.printf("Saved Wi-Fi connect result %d, last disconnect reason %u\n", (int)r,
                  (unsigned)lastDiscReason);
    if (r == J_OK) {
      mdnsStart();
      Serial.printf("Connected, http://%s.local, free heap %u\n", mdnsHost, (unsigned)ESP.getFreeHeap());
    } else {
      WiFi.disconnect();
      enterSetup();
    }
  } else {
    enterSetup();
  }
}

static void tick() {
  server.handleClient();
  buttonTick();
  setupTick();
  if (txtDirty && mdnsUp) {
    txtDirty = false;
    mdnsTxt();
  }
#if STATUS_LED_PIN >= 0
  digitalWrite(STATUS_LED_PIN, setupActive ? ((millis() / 500) & 1) : 0);
#endif
  flushStorage();

  static uint32_t last = 0, lastFrames = 0;
  uint32_t now = millis();
  if (now - last >= 10000) {
    uint32_t f = frames;
    Serial.printf("FPS %.1f, free heap %u\n", (f - lastFrames) * 1000.0f / (now - last),
                  (unsigned)ESP.getFreeHeap());
    lastFrames = f;
    last = now;
  }
  delay(2);
}

}  // namespace led

void setup() { led::begin(); }
void loop() { led::tick(); }
