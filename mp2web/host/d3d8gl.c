// Drawing back end: turns the recorded Direct3D 8 state into OpenGL calls.
// It keeps to what WebGL 2 also has (OpenGL ES 3.0), so the same code can draw in a browser later.
//
// Conventions. Everything is drawn into an off-screen target whose row 0 is the top of the picture, as in Direct3D.
// So nothing in a texture or render target is ever upside down, and only the final copy to the window flips.
// Seen from OpenGL the picture is mirrored, which is why front faces and cull modes are swapped below.
#ifdef __EMSCRIPTEN__ // in the browser these run on the page's main thread; host/web.c hands the game's calls over
#define gfx_draw gfxm_draw
#define gfx_clear gfxm_clear
#define gfx_present gfxm_present
#define gfx_resource_freed gfxm_resource_freed
#define gfx_read_front gfxm_read_front
#endif
#include "win32.h"
#include "d3d8.h"
#include <SDL3/SDL.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#include <GLES3/gl3.h>
#define GLSL_VERSION "#version 300 es\nprecision highp float;\n"
#else
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#define GLSL_VERSION "#version 410 core\n"
#endif
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))


static SDL_Window *window;
static int off;                 // MP2_HEADLESS=1: no window, nothing drawn
static int tw, th;              // size of the off-screen target (the back buffer)
static GLuint fbo, fbo_colour, fbo_depth, vao, stream_vbo, stream_ibo;
static GLuint front_fbo, front_colour; // the picture last presented, for GetFrontBuffer
typedef struct GLRes { GLuint id; uint32_t version; int valid, tag; } GLRes; // tag: 1 texture, 3 buffer, 4 renderbuffer
static GLRes *glres;
static int glres_n;

static void once(const char *what, uint32_t v) { // report something not drawn correctly yet, one time each
  static struct { const char *what; uint32_t v; } seen[256];
  static int n;
  for (int i = 0; i < n; i++) if (seen[i].what == what && seen[i].v == v) return;
  if (n < 256) { seen[n].what = what; seen[n++].v = v; }
  fprintf(stderr, "gfx: not handled yet: %s %u (%x), first at frame %u\n", what, v, v, d3d8_frame);
}

// ---- window --------------------------------------------------------------------------------------------------
static int init(void) {
  static int done;
  if (done) return !off;
  done = 1;
  if (getenv("MP2_HEADLESS")) { off = 1; return 0; }
  if (!SDL_Init(SDL_INIT_VIDEO)) { fprintf(stderr, "gfx: SDL_Init failed: %s\n", SDL_GetError()); off = 1; return 0; }
#ifdef __EMSCRIPTEN__
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES); // WebGL 2
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#else
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif
  tw = (int)d3d_dev.pp[0]; th = (int)d3d_dev.pp[1];
  window = SDL_CreateWindow("Max Payne 2", tw, th, SDL_WINDOW_OPENGL);
  if (!window || !SDL_GL_CreateContext(window)) { fprintf(stderr, "gfx: no window or OpenGL context: %s\n", SDL_GetError()); off = 1; return 0; }
  SDL_GL_SetSwapInterval(0);
  snd_start();
  fprintf(stderr, "gfx: %s, %dx%d\n", (const char *)glGetString(GL_RENDERER), tw, th);
  glGenVertexArrays(1, &vao);
  glBindVertexArray(vao);
  glGenBuffers(1, &stream_vbo);
  glGenBuffers(1, &stream_ibo);
  glGenFramebuffers(1, &fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glGenTextures(1, &fbo_colour);
  glBindTexture(GL_TEXTURE_2D, fbo_colour);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_colour, 0);
  glGenRenderbuffers(1, &fbo_depth);
  glBindRenderbuffer(GL_RENDERBUFFER, fbo_depth);
  glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, tw, th);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fbo_depth);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "gfx: off-screen target incomplete\n");
  glGenFramebuffers(1, &front_fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, front_fbo);
  glGenTextures(1, &front_colour);
  glBindTexture(GL_TEXTURE_2D, front_colour);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, front_colour, 0);
  glClearColor(0, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glClearColor(0, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  return 1;
}

// ---- screenshots: MP2_SHOT=<frame>[,<frame>...] writes out/shot_<frame>.png ----------------------------------
static uint32_t crc_table[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
  if (!crc_table[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t k = i; for (int j = 0; j < 8; j++) k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1; crc_table[i] = k; }
  c = ~c;
  while (n--) c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
  return ~c;
}
static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
  uint8_t len[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
  uint8_t *both = malloc(n + 4);
  memcpy(both, type, 4);
  if (n) memcpy(both + 4, data, n);
  uint32_t c = crc(0, both, n + 4);
  uint8_t cb[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
  fwrite(len, 1, 4, f);
  fwrite(both, 1, n + 4, f);
  fwrite(cb, 1, 4, f);
  free(both);
}
static void screenshot(uint32_t frame) {
  char path[64];
  if (frame >= 1000000000u) snprintf(path, sizeof path, "out/shot_t%u.png", frame - 1000000000u);
  else snprintf(path, sizeof path, "out/shot_%u.png", frame);
  size_t row = (size_t)tw * 3 + 1, raw_n = row * (size_t)th;
  uint8_t *rgba = malloc((size_t)tw * th * 4), *raw = malloc(raw_n), *z = malloc(raw_n + raw_n / 65535 * 5 + 16);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glReadPixels(0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, rgba); // row 0 is the top of the picture
  for (int y = 0; y < th; y++) {
    raw[row * y] = 0;
    for (int x = 0; x < tw; x++) memcpy(raw + row * y + 1 + 3 * x, rgba + 4 * ((size_t)y * tw + x), 3);
  }
  size_t zn = 0;
  uint32_t a = 1, b = 0;
  z[zn++] = 0x78; z[zn++] = 0x01;
  for (size_t o = 0; o < raw_n;) { // stored (uncompressed) blocks
    size_t n = raw_n - o < 65535 ? raw_n - o : 65535;
    z[zn++] = o + n == raw_n;
    z[zn++] = (uint8_t)n; z[zn++] = (uint8_t)(n >> 8); z[zn++] = (uint8_t)~n; z[zn++] = (uint8_t)(~n >> 8);
    memcpy(z + zn, raw + o, n);
    zn += n; o += n;
  }
  for (size_t i = 0; i < raw_n; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
  z[zn++] = (uint8_t)(b >> 8); z[zn++] = (uint8_t)b; z[zn++] = (uint8_t)(a >> 8); z[zn++] = (uint8_t)a;
  FILE *f = fopen(path, "wb");
  if (f) {
    uint8_t hdr[13] = {(uint8_t)(tw >> 24), (uint8_t)(tw >> 16), (uint8_t)(tw >> 8), (uint8_t)tw, (uint8_t)(th >> 24), (uint8_t)(th >> 16), (uint8_t)(th >> 8), (uint8_t)th, 8, 2, 0, 0, 0};
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    chunk(f, "IHDR", hdr, 13);
    chunk(f, "IDAT", z, (uint32_t)zn);
    chunk(f, "IEND", 0, 0);
    fclose(f);
    fprintf(stderr, "gfx: wrote %s\n", path);
  }
  free(rgba); free(raw); free(z);
}
// MP2_SHOT_SECS=<seconds>[,...]: also by time since the start, as out/shot_t<seconds>.png (frame counts say little while loading)
static int want_shot_secs(void) {
  static int next = -1, list[64], n;
  static time_t t0;
  if (next < 0) {
    next = 0; t0 = time(0);
    for (const char *s = getenv("MP2_SHOT_SECS"); s && *s && n < 64;) { list[n++] = atoi(s); s = strchr(s, ','); if (s) s++; }
  }
  if (next < n && time(0) - t0 >= list[next]) return list[next++];
  return -1;
}
static int want_shot(uint32_t frame) {
  const char *s = getenv("MP2_SHOT");
  while (s && *s) {
    if ((uint32_t)strtoul(s, 0, 10) == frame) return 1;
    s = strchr(s, ',');
    if (s) s++;
  }
  return 0;
}

// ---- keyboard and mouse into the DirectInput state -----------------------------------------------------------
// Keys: SDL scan code, DirectInput code, Windows virtual key, and the character typed (unshifted), if any.
static const struct KeyMap { SDL_Scancode s; uint8_t dik, vk, ch; } keymap[] = {
  {SDL_SCANCODE_ESCAPE, 0x01, 0x1B, 27}, {SDL_SCANCODE_1, 0x02, 0x31, 49}, {SDL_SCANCODE_2, 0x03, 0x32, 50},
  {SDL_SCANCODE_3, 0x04, 0x33, 51}, {SDL_SCANCODE_4, 0x05, 0x34, 52}, {SDL_SCANCODE_5, 0x06, 0x35, 53},
  {SDL_SCANCODE_6, 0x07, 0x36, 54}, {SDL_SCANCODE_7, 0x08, 0x37, 55}, {SDL_SCANCODE_8, 0x09, 0x38, 56},
  {SDL_SCANCODE_9, 0x0A, 0x39, 57}, {SDL_SCANCODE_0, 0x0B, 0x30, 48}, {SDL_SCANCODE_MINUS, 0x0C, 0xBD, 45},
  {SDL_SCANCODE_EQUALS, 0x0D, 0xBB, 61}, {SDL_SCANCODE_BACKSPACE, 0x0E, 0x08, 8}, {SDL_SCANCODE_TAB, 0x0F, 0x09, 9},
  {SDL_SCANCODE_Q, 0x10, 0x51, 113}, {SDL_SCANCODE_W, 0x11, 0x57, 119}, {SDL_SCANCODE_E, 0x12, 0x45, 101},
  {SDL_SCANCODE_R, 0x13, 0x52, 114}, {SDL_SCANCODE_T, 0x14, 0x54, 116}, {SDL_SCANCODE_Y, 0x15, 0x59, 121},
  {SDL_SCANCODE_U, 0x16, 0x55, 117}, {SDL_SCANCODE_I, 0x17, 0x49, 105}, {SDL_SCANCODE_O, 0x18, 0x4F, 111},
  {SDL_SCANCODE_P, 0x19, 0x50, 112}, {SDL_SCANCODE_LEFTBRACKET, 0x1A, 0xDB, 91}, {SDL_SCANCODE_RIGHTBRACKET, 0x1B, 0xDD, 93},
  {SDL_SCANCODE_RETURN, 0x1C, 0x0D, 13}, {SDL_SCANCODE_LCTRL, 0x1D, 0x11, 0}, {SDL_SCANCODE_A, 0x1E, 0x41, 97},
  {SDL_SCANCODE_S, 0x1F, 0x53, 115}, {SDL_SCANCODE_D, 0x20, 0x44, 100}, {SDL_SCANCODE_F, 0x21, 0x46, 102},
  {SDL_SCANCODE_G, 0x22, 0x47, 103}, {SDL_SCANCODE_H, 0x23, 0x48, 104}, {SDL_SCANCODE_J, 0x24, 0x4A, 106},
  {SDL_SCANCODE_K, 0x25, 0x4B, 107}, {SDL_SCANCODE_L, 0x26, 0x4C, 108}, {SDL_SCANCODE_SEMICOLON, 0x27, 0xBA, 59},
  {SDL_SCANCODE_APOSTROPHE, 0x28, 0xDE, 39}, {SDL_SCANCODE_GRAVE, 0x29, 0xC0, 96}, {SDL_SCANCODE_LSHIFT, 0x2A, 0x10, 0},
  {SDL_SCANCODE_BACKSLASH, 0x2B, 0xDC, 92}, {SDL_SCANCODE_Z, 0x2C, 0x5A, 122}, {SDL_SCANCODE_X, 0x2D, 0x58, 120},
  {SDL_SCANCODE_C, 0x2E, 0x43, 99}, {SDL_SCANCODE_V, 0x2F, 0x56, 118}, {SDL_SCANCODE_B, 0x30, 0x42, 98},
  {SDL_SCANCODE_N, 0x31, 0x4E, 110}, {SDL_SCANCODE_M, 0x32, 0x4D, 109}, {SDL_SCANCODE_COMMA, 0x33, 0xBC, 44},
  {SDL_SCANCODE_PERIOD, 0x34, 0xBE, 46}, {SDL_SCANCODE_SLASH, 0x35, 0xBF, 47}, {SDL_SCANCODE_RSHIFT, 0x36, 0x10, 0},
  {SDL_SCANCODE_LALT, 0x38, 0x12, 0}, {SDL_SCANCODE_SPACE, 0x39, 0x20, 32}, {SDL_SCANCODE_CAPSLOCK, 0x3A, 0x14, 0},
  {SDL_SCANCODE_F1, 0x3B, 0x70, 0}, {SDL_SCANCODE_F2, 0x3C, 0x71, 0}, {SDL_SCANCODE_F3, 0x3D, 0x72, 0},
  {SDL_SCANCODE_F4, 0x3E, 0x73, 0}, {SDL_SCANCODE_F5, 0x3F, 0x74, 0}, {SDL_SCANCODE_F6, 0x40, 0x75, 0},
  {SDL_SCANCODE_F7, 0x41, 0x76, 0}, {SDL_SCANCODE_F8, 0x42, 0x77, 0}, {SDL_SCANCODE_F9, 0x43, 0x78, 0},
  {SDL_SCANCODE_F10, 0x44, 0x79, 0}, {SDL_SCANCODE_F11, 0x57, 0x7A, 0}, {SDL_SCANCODE_F12, 0x58, 0x7B, 0},
  {SDL_SCANCODE_RCTRL, 0x9D, 0x11, 0}, {SDL_SCANCODE_RALT, 0xB8, 0x12, 0}, {SDL_SCANCODE_HOME, 0xC7, 0x24, 0},
  {SDL_SCANCODE_UP, 0xC8, 0x26, 0}, {SDL_SCANCODE_PAGEUP, 0xC9, 0x21, 0}, {SDL_SCANCODE_LEFT, 0xCB, 0x25, 0},
  {SDL_SCANCODE_RIGHT, 0xCD, 0x27, 0}, {SDL_SCANCODE_END, 0xCF, 0x23, 0}, {SDL_SCANCODE_DOWN, 0xD0, 0x28, 0},
  {SDL_SCANCODE_PAGEDOWN, 0xD1, 0x22, 0}, {SDL_SCANCODE_INSERT, 0xD2, 0x2D, 0}, {SDL_SCANCODE_DELETE, 0xD3, 0x2E, 0},
};
static void key_event(const struct KeyMap *k, int down) {
  input_key(k->dik, down);
  window_key(k->vk, k->dik & 0x7F, down, k->ch);
}
static const struct KeyMap *key_by_sdl(SDL_Scancode s) {
  for (unsigned i = 0; i < sizeof keymap / sizeof *keymap; i++) if (keymap[i].s == s) return &keymap[i];
  return 0;
}
static const struct KeyMap *key_by_dik(unsigned dik) {
  for (unsigned i = 0; i < sizeof keymap / sizeof *keymap; i++) if (keymap[i].dik == dik) return &keymap[i];
  return 0;
}
// For the Windows keyboard functions in window.c, from the same table. A scan code with 0x80 is an extended key.
unsigned key_vk_of_scan(unsigned scan) { const struct KeyMap *k = key_by_dik(scan); return k ? k->vk : 0; }
unsigned key_scan_of_vk(unsigned vk) {
  for (unsigned i = 0; i < sizeof keymap / sizeof *keymap; i++) if (keymap[i].vk == vk) return keymap[i].dik;
  return 0;
}
unsigned key_char_of_vk(unsigned vk) {
  for (unsigned i = 0; i < sizeof keymap / sizeof *keymap; i++) if (keymap[i].vk == vk) return keymap[i].ch;
  return 0;
}
#ifdef __EMSCRIPTEN__
// On-screen touch controls in the page call mp2_touch on the page's main thread. Events wait here until
// pump_events, which runs on the same thread while the game thread waits, so the game never sees them mid-frame.
// kind 1: key (DirectInput code, down); 2: mouse move (dx, dy); 3: mouse button (button, down); 4: wheel (steps).
static int touchq[256][3];
static unsigned tq_head, tq_tail;
EMSCRIPTEN_KEEPALIVE void mp2_touch(int kind, int a, int b) {
  if (tq_tail - tq_head >= 256) return;
  int *q = touchq[tq_tail++ & 255];
  q[0] = kind; q[1] = a; q[2] = b;
}
static void touch_drain(void) {
  while (tq_head != tq_tail) {
    int *q = touchq[tq_head++ & 255];
    const struct KeyMap *k;
    switch (q[0]) {
      case 1: if ((k = key_by_dik((unsigned)q[1]))) key_event(k, q[2] != 0); break;
      case 2: input_mouse_move(q[1], q[2], 0); window_mouse_move(q[1], q[2], 1); break;
      case 3: input_mouse_button(q[1], q[2] != 0); window_mouse_button(q[1], q[2] != 0); break;
      case 4: input_mouse_move(0, 0, q[1] * 120); break;
    }
  }
}
#endif
static void pump_events(void) {
  SDL_Event e;
#ifdef __EMSCRIPTEN__
  touch_drain();
#endif
  while (SDL_PollEvent(&e)) {
    switch (e.type) {
      case SDL_EVENT_QUIT: fprintf(stderr, "gfx: window closed\n"); exit(0);
      case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: { const struct KeyMap *k = key_by_sdl(e.key.scancode);
        { static int on = -1; if (on < 0) on = getenv("MP2_KEYLOG") != 0; if (on) fprintf(stderr, "key: scancode %d %s repeat %d known %d\n", (int)e.key.scancode, e.type == SDL_EVENT_KEY_DOWN ? "down" : "up", (int)e.key.repeat, k != 0); } // MP2_KEYLOG: every key the host hands over
        if (k && !e.key.repeat) key_event(k, e.type == SDL_EVENT_KEY_DOWN); break; }
      case SDL_EVENT_MOUSE_MOTION: input_mouse_move((int)e.motion.xrel, (int)e.motion.yrel, 0); window_mouse_move((int)e.motion.x, (int)e.motion.y, 0); break;
      case SDL_EVENT_MOUSE_WHEEL: input_mouse_move(0, 0, (int)(e.wheel.y * 120)); break;
      case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
        int b = e.button.button == SDL_BUTTON_LEFT ? 0 : e.button.button == SDL_BUTTON_RIGHT ? 1 : e.button.button == SDL_BUTTON_MIDDLE ? 2 : -1;
        input_mouse_button(b, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN); window_mouse_button(b, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        break;
      }
    }
  }
}

// MP2_INPUT=<frame>:<DirectInput key code, hex>[:<frames held>],... presses keys by script, for testing without a person.
// Codes 100, 101 and 102 are mouse x, mouse y and left click.
static float last_x = -1, last_y = -1, pointer_x = -1, pointer_y = -1; // top-left of the last thing drawn: this frame so far, and the frame before (the game's own pointer)
static void scripted_input(uint32_t frame) {
  static int state[64]; // per script entry, for 106: frames on target, then -(frames since the press)
  int idx = -1;
  const char *s = getenv("MP2_INPUT");
  while (s && *s) {
    unsigned f = 0, k = 0, hold = 3;
    sscanf(s, "%u:%x:%u", &f, &k, &hold);
    idx++;
    if (k == 0x106 && frame >= f && idx < 64 && state[idx] > -1000 && pointer_x >= 0) { // 106: walk the game's pointer to x*1000+y, then click
      float dx = (float)(hold / 1000) - pointer_x, dy = (float)(hold % 1000) - pointer_y;
      if (state[idx] < 0) { if (--state[idx] == -6) { input_mouse_button(0, 0); window_mouse_button(0, 0); state[idx] = -1000; } }
      else if (dx > -3 && dx < 3 && dy > -3 && dy < 3) { if (++state[idx] == 10) { input_mouse_button(0, 1); window_mouse_button(0, 1); state[idx] = -1; } }
      else {
        int mx = (int)(dx / 4), my = (int)(dy / 4);
        if (!mx && (dx >= 3 || dx <= -3)) mx = dx > 0 ? 1 : -1;
        if (!my && (dy >= 3 || dy <= -3)) my = dy > 0 ? 1 : -1;
        state[idx] = 0;
        input_mouse_move(mx, my, 0); window_mouse_move(mx, my, 1);
      }
    }
    if (k == 0x100 && frame == f) { input_mouse_move((int)hold - 1000, 0, 0); window_mouse_move((int)hold - 1000, 0, 1); } // 100: move x by (third field - 1000)
    if (k == 0x101 && frame == f) { input_mouse_move(0, (int)hold - 1000, 0); window_mouse_move(0, (int)hold - 1000, 1); } // 101: move y
    if (k == 0x102 && (frame == f || frame == f + hold)) { input_mouse_button(0, frame == f); window_mouse_button(0, frame == f); } // 102: left click
    if (k == 0x104 && frame >= f && frame < f + hold) { input_mouse_move(1, 0, 0); window_mouse_move(1, 0, 1); } // 104: one step right per frame, for <third field> frames
    if (k == 0x105 && frame >= f && frame < f + hold) { input_mouse_move(0, 1, 0); window_mouse_move(0, 1, 1); } // 105: one step down per frame
    if (k < 256 && key_by_dik(k) && (frame == f || frame == f + hold)) key_event(key_by_dik(k), frame == f);
    s = strchr(s, ',');
    if (s) s++;
  }
}

// GetFrontBuffer: the picture last presented, as A8R8G8B8 rows (bytes B, G, R, A), scaled to w x h.
void gfx_read_front(uint8_t *dst, uint32_t w, uint32_t h, uint32_t pitch) {
  if (!init() || !w || !h) return;
  uint8_t *rgba = malloc((size_t)tw * th * 4);
  glBindFramebuffer(GL_FRAMEBUFFER, front_fbo);
  glReadPixels(0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, rgba); // row 0 is the top of the picture
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  for (uint32_t y = 0; y < h; y++) {
    const uint8_t *row = rgba + (size_t)((uint64_t)y * (uint32_t)th / h) * tw * 4;
    uint8_t *o = dst + (size_t)y * pitch;
    for (uint32_t x = 0; x < w; x++) {
      const uint8_t *p = row + (size_t)((uint64_t)x * (uint32_t)tw / w) * 4;
      o[4 * x] = p[2]; o[4 * x + 1] = p[1]; o[4 * x + 2] = p[0]; o[4 * x + 3] = 0xFF;
    }
  }
  free(rgba);
}

void gfx_present(void) {
  pointer_x = last_x; pointer_y = last_y; last_x = last_y = -1;
  scripted_input(d3d8_frame);
  if (!init()) return;
  if (want_shot(d3d8_frame)) screenshot(d3d8_frame);
  { int secs = want_shot_secs(); if (secs >= 0) screenshot(1000000000u + (uint32_t)secs); }
  glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
  glDisable(GL_SCISSOR_TEST);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, front_fbo); // keep what is shown, for GetFrontBuffer
  glBlitFramebuffer(0, 0, tw, th, 0, 0, tw, th, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  int ww, wh;
  SDL_GetWindowSizeInPixels(window, &ww, &wh);
  glDisable(GL_SCISSOR_TEST);
  glBlitFramebuffer(0, 0, tw, th, 0, wh, ww, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR); // flipped: row 0 goes to the top
  glColorMask(0, 0, 0, 1); // a web page shows through wherever the canvas has alpha below one; the game's alpha is not coverage
  glClearColor(0, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  glColorMask(1, 1, 1, 1);
  SDL_GL_SwapWindow(window);
  pump_events();
}

// ---- textures ------------------------------------------------------------------------------------------------
static GLRes *glres_at(int i) {
  if (i >= glres_n) {
    glres = realloc(glres, (size_t)(i + 64) * sizeof *glres);
    memset(glres + glres_n, 0, (size_t)(i + 64 - glres_n) * sizeof *glres);
    glres_n = i + 64;
  }
  return &glres[i];
}
static void targets_drop(void);
void gfx_resource_freed(int i) {
  if (off || i >= glres_n || !glres[i].valid) return;
  if (glres[i].tag == 1) glDeleteTextures(1, &glres[i].id);
  else if (glres[i].tag == 4) glDeleteRenderbuffers(1, &glres[i].id);
  else glDeleteBuffers(1, &glres[i].id);
  memset(&glres[i], 0, sizeof *glres);
  targets_drop(); // a framebuffer object may still point at it
}
// One level's pixels as RGBA bytes (or passed through when compressed). Returns the GL compressed format, or 0.
static GLenum to_rgba(const Res *s, uint8_t *out) {
  const uint8_t *p = MEM + s->mem;
  uint32_t n = s->w * s->h;
  switch (s->format) {
    case 21: for (uint32_t i = 0; i < n; i++) { out[4 * i] = p[4 * i + 2]; out[4 * i + 1] = p[4 * i + 1]; out[4 * i + 2] = p[4 * i]; out[4 * i + 3] = p[4 * i + 3]; } return 0;
    case 22: for (uint32_t i = 0; i < n; i++) { out[4 * i] = p[4 * i + 2]; out[4 * i + 1] = p[4 * i + 1]; out[4 * i + 2] = p[4 * i]; out[4 * i + 3] = 255; } return 0;
    case 20: for (uint32_t i = 0; i < n; i++) { out[4 * i] = p[3 * i + 2]; out[4 * i + 1] = p[3 * i + 1]; out[4 * i + 2] = p[3 * i]; out[4 * i + 3] = 255; } return 0;
    case 23: for (uint32_t i = 0; i < n; i++) { uint32_t v = p[2 * i] | p[2 * i + 1] << 8; out[4 * i] = (uint8_t)((v >> 11) * 255 / 31); out[4 * i + 1] = (uint8_t)(((v >> 5) & 63) * 255 / 63); out[4 * i + 2] = (uint8_t)((v & 31) * 255 / 31); out[4 * i + 3] = 255; } return 0;
    case 24: case 25: for (uint32_t i = 0; i < n; i++) { uint32_t v = p[2 * i] | p[2 * i + 1] << 8; out[4 * i] = (uint8_t)(((v >> 10) & 31) * 255 / 31); out[4 * i + 1] = (uint8_t)(((v >> 5) & 31) * 255 / 31); out[4 * i + 2] = (uint8_t)((v & 31) * 255 / 31); out[4 * i + 3] = s->format == 24 || (v & 0x8000) ? 255 : 0; } return 0;
    case 26: case 30: for (uint32_t i = 0; i < n; i++) { uint32_t v = p[2 * i] | p[2 * i + 1] << 8; out[4 * i] = (uint8_t)(((v >> 8) & 15) * 17); out[4 * i + 1] = (uint8_t)(((v >> 4) & 15) * 17); out[4 * i + 2] = (uint8_t)((v & 15) * 17); out[4 * i + 3] = s->format == 30 ? 255 : (uint8_t)((v >> 12) * 17); } return 0;
    case 28: for (uint32_t i = 0; i < n; i++) { out[4 * i] = out[4 * i + 1] = out[4 * i + 2] = 0; out[4 * i + 3] = p[i]; } return 0;
    case 50: for (uint32_t i = 0; i < n; i++) { out[4 * i] = out[4 * i + 1] = out[4 * i + 2] = p[i]; out[4 * i + 3] = 255; } return 0;
    case 51: for (uint32_t i = 0; i < n; i++) { out[4 * i] = out[4 * i + 1] = out[4 * i + 2] = p[2 * i]; out[4 * i + 3] = p[2 * i + 1]; } return 0;
  }
  if (s->format == FOURCC('D', 'X', 'T', '1')) return GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
  if (s->format == FOURCC('D', 'X', 'T', '2') || s->format == FOURCC('D', 'X', 'T', '3')) return GL_COMPRESSED_RGBA_S3TC_DXT3_EXT;
  if (s->format == FOURCC('D', 'X', 'T', '4') || s->format == FOURCC('D', 'X', 'T', '5')) return GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
  once("texture format", s->format);
  memset(out, 255, 4 * (size_t)n);
  return 0;
}
static GLuint texture_for(int i) {
  Res *t = &d3d_res[i];
  GLRes *g = glres_at(i);
  int cube = t->kind == K_CUBE, faces = cube ? 6 : 1;
  GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
  if (t->kind != K_TEXTURE && !cube) { once("texture kind", t->kind); return 0; }
  int fresh = !g->valid;
  if (fresh) { glGenTextures(1, &g->id); g->valid = 1; g->tag = 1; g->version = ~t->version; }
  glBindTexture(target, g->id);
  if (t->usage & 3) { // drawn into by the game (render target or depth): storage only, nothing to upload
    if (fresh) {
      for (int f = 0; f < faces; f++) glTexImage2D(cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f : GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)t->w, (GLsizei)t->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
      glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 0);
    }
    return g->id;
  }
  if (g->version != t->version) {
    g->version = t->version;
    static uint8_t *buf;
    static size_t cap;
    int last = -1;
    for (uint32_t l = 0; l < t->levels; l++) {
      int have = 0;
      for (int f = 0; f < faces; f++) have += d3d_res[t->subs[(uint32_t)f * t->levels + l]].mem != 0;
      if (!have) break; // levels the game never filled are left out
      for (int f = 0; f < faces; f++) {
        Res *s = &d3d_res[t->subs[(uint32_t)f * t->levels + l]];
        GLenum ft = cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f : GL_TEXTURE_2D;
        size_t need = 4 * (size_t)s->w * s->h;
        if (need > cap) { buf = realloc(buf, need); cap = need; }
        if (!s->mem) { memset(buf, 0, need); glTexImage2D(ft, (GLint)l, GL_RGBA8, (GLsizei)s->w, (GLsizei)s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf); continue; }
        GLenum comp = to_rgba(s, buf);
        if (comp) glCompressedTexImage2D(ft, (GLint)l, comp, (GLsizei)s->w, (GLsizei)s->h, 0, (GLsizei)s->size, MEM + s->mem);
        else glTexImage2D(ft, (GLint)l, GL_RGBA8, (GLsizei)s->w, (GLsizei)s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
      }
      last = (int)l;
    }
    if (last < 0) {
      static const uint8_t black[4] = {0, 0, 0, 255};
      for (int f = 0; f < faces; f++) glTexImage2D(cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f : GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
      last = 0;
    }
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, last);
  }
  return g->id;
}
static GLenum address(uint32_t a) { return a == 1 ? GL_REPEAT : a == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE; }
static void sampler(GLenum target, uint32_t stage, int has_mips) {
  const uint32_t *t = d3d_dev.tss[stage];
  uint32_t mag = t[16], min = t[17], mip = has_mips ? t[18] : 0;
  glTexParameteri(target, GL_TEXTURE_WRAP_S, (GLint)address(t[13]));
  glTexParameteri(target, GL_TEXTURE_WRAP_T, (GLint)address(t[14]));
  glTexParameteri(target, GL_TEXTURE_MAG_FILTER, mag >= 2 ? GL_LINEAR : GL_NEAREST);
  GLint f = min >= 2 ? (mip >= 2 ? GL_LINEAR_MIPMAP_LINEAR : mip == 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR)
                     : (mip >= 2 ? GL_NEAREST_MIPMAP_LINEAR : mip == 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
  glTexParameteri(target, GL_TEXTURE_MIN_FILTER, f);
}

// ---- shaders -------------------------------------------------------------------------------------------------
// One GL program per combination of vertex processing (a vertex format with its lighting, fog and texture
// coordinate setup, or one of the game's vertex shaders) and pixel processing (the texture stage setup, or one of
// the game's pixel shaders). Built when first needed.
typedef struct Key {
  uint32_t vs, fvf, ps;           // vs/ps: 0 for fixed function, else the game's shader handle
  uint8_t lighting, nlights, colorvertex, src[4], specular_on; // src: diffuse, specular, ambient, emissive material source
  uint8_t fog;                    // 0 off, 1 from the vertex (specular alpha or oFog), 2 exp, 3 exp2, 4 linear by depth
  uint8_t tcgen[8], tcxf[8];      // per stage: generated coordinates (1 normal, 2 position, 3 reflection); transform count, +8 projected
  uint8_t spec_add, alpha_func, stages;
  uint8_t op[8][2], arg[8][6];    // colour op, alpha op; colour args 1 2 0, alpha args 1 2 0
  uint8_t has_tex[8], tci[8], result_temp[8], cube[8];
  uint8_t clip;                   // user clip plane 0 is on
} Key;
typedef struct Program {
  Key key; GLuint id;
  GLint u_vp, u_wvp, u_wv, u_tfactor, u_alpharef, u_fogc, u_fogp, u_c, u_pc, u_texmat, u_bem, u_clip;
  GLint u_mat, u_mpow, u_amb, u_ldif, u_lspc, u_lamb, u_lpos, u_ldir, u_latt, u_lspot;
} Program;
static Program programs[1024];
static int program_n;

static char *src;
static size_t src_n, src_cap;
static void emit(const char *fmt, ...) {
  va_list ap;
  for (;;) {
    va_start(ap, fmt);
    int n = vsnprintf(src + src_n, src_cap - src_n, fmt, ap);
    va_end(ap);
    if ((size_t)n < src_cap - src_n) { src_n += (size_t)n; return; }
    src_cap = src_cap * 2 + (size_t)n + 1024;
    src = realloc(src, src_cap);
  }
}
static GLuint compile(GLenum type, const char *text) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &text, 0);
  glCompileShader(s);
  GLint ok;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) { char log[2000]; glGetShaderInfoLog(s, sizeof log, 0, log); fprintf(stderr, "gfx: shader failed to compile:\n%s\n%s\n", log, text); exit(2); }
  return s;
}
static const char *arg_expr(uint8_t a, int stage, int alpha) {
  static char buf[4][96];
  static int k;
  char *o = buf[k++ & 3];
  const char *base;
  switch (a & 15) {
    case 0: base = "v_dif"; break;
    case 1: base = stage ? "cur" : "v_dif"; break;
    case 2: { static char t[8][8]; snprintf(t[stage], 8, "tex%d", stage); base = t[stage]; break; }
    case 3: base = "u_tfactor"; break;
    case 4: base = "v_spc"; break;
    default: base = "tmp"; break;
  }
  const char *sw = alpha || (a & 0x20) ? ".aaaa" : "";
  if (a & 0x10) snprintf(o, 96, "(vec4(1.0) - %s%s)", base, sw);
  else snprintf(o, 96, "%s%s", base, sw);
  return o;
}
static void emit_op(const char *dst, const char *mask, uint8_t op, const Key *k, int s, int alpha) {
  const uint8_t *a = k->arg[s] + (alpha ? 3 : 0);
  char a1[96], a2[96], a0[96];
  snprintf(a1, 96, "%s", arg_expr(a[0], s, alpha));
  snprintf(a2, 96, "%s", arg_expr(a[1], s, alpha));
  snprintf(a0, 96, "%s", arg_expr(a[2], s, alpha));
  const char *cur_a = s ? "cur.a" : "v_dif.a";
  char e[400];
  switch (op) {
    case 2: snprintf(e, 400, "%s", a1); break;
    case 3: snprintf(e, 400, "%s", a2); break;
    case 4: snprintf(e, 400, "%s * %s", a1, a2); break;
    case 5: snprintf(e, 400, "%s * %s * 2.0", a1, a2); break;
    case 6: snprintf(e, 400, "%s * %s * 4.0", a1, a2); break;
    case 7: snprintf(e, 400, "%s + %s", a1, a2); break;
    case 8: snprintf(e, 400, "%s + %s - 0.5", a1, a2); break;
    case 9: snprintf(e, 400, "(%s + %s - 0.5) * 2.0", a1, a2); break;
    case 10: snprintf(e, 400, "%s - %s", a1, a2); break;
    case 11: snprintf(e, 400, "%s + %s - %s * %s", a1, a2, a1, a2); break;
    case 12: snprintf(e, 400, "mix(%s, %s, v_dif.a)", a2, a1); break;
    case 13: snprintf(e, 400, "mix(%s, %s, tex%d.a)", a2, a1, s); break;
    case 14: snprintf(e, 400, "mix(%s, %s, u_tfactor.a)", a2, a1); break;
    case 15: snprintf(e, 400, "%s + %s * (1.0 - tex%d.a)", a1, a2, s); break;
    case 16: snprintf(e, 400, "mix(%s, %s, %s)", a2, a1, cur_a); break;
    case 18: snprintf(e, 400, "%s + %s.aaaa * %s", a1, a1, a2); break;
    case 19: snprintf(e, 400, "%s * %s + %s.aaaa", a1, a2, a1); break;
    case 20: snprintf(e, 400, "(vec4(1.0) - %s.aaaa) * %s + %s", a1, a2, a1); break;
    case 21: snprintf(e, 400, "(vec4(1.0) - %s) * %s + %s.aaaa", a1, a2, a1); break;
    case 24: snprintf(e, 400, "vec4(clamp(dot(%s.rgb - 0.5, %s.rgb - 0.5) * 4.0, 0.0, 1.0))", a1, a2); break;
    case 25: snprintf(e, 400, "%s + %s * %s", a0, a1, a2); break;
    case 26: snprintf(e, 400, "mix(%s, %s, %s)", a2, a1, a0); break;
    default: once("texture stage operation", op); snprintf(e, 400, "%s", a1); break;
  }
  emit("  %s.%s = clamp(%s, 0.0, 1.0).%s;\n", dst, mask, e, mask);
}

// ---- the game's own shaders: Direct3D 8 token streams to GLSL -----------------------------------------------------
static int tok_type(uint32_t t) { return (int)((t >> 28) & 7); }
static int tok_num(uint32_t t) { return (int)(t & 0x1FFF); }
static const char *mask_of(uint32_t t) { // destination write mask
  static char m[8][5];
  static int k;
  char *o = m[k++ & 7];
  int n = 0;
  for (int i = 0; i < 4; i++) if (t & (0x10000u << i)) o[n++] = "xyzw"[i];
  o[n] = 0;
  if (!n) memcpy(o, "xyzw", 5);
  return o;
}
// A source operand as a vec4 expression.
static const char *src_of(uint32_t t, int ps) {
  static char b[8][160];
  static int k;
  char *o = b[k++ & 7], reg[64], sw[5];
  int n = tok_num(t);
  if (ps) snprintf(reg, sizeof reg, "%c%d", "rvct"[tok_type(t) & 3], n);
  else switch (tok_type(t)) {
    case 0: snprintf(reg, sizeof reg, "r%d", n); break;
    case 1: snprintf(reg, sizeof reg, "i%d", n); break;
    case 2: if (t & 0x2000) snprintf(reg, sizeof reg, "c[clamp(a0 + %d, 0, 95)]", n); else snprintf(reg, sizeof reg, "c[%d]", n < 96 ? n : 0); break;
    default: snprintf(reg, sizeof reg, "vec4(0.0)"); break;
  }
  for (int i = 0; i < 4; i++) sw[i] = "xyzw"[(t >> (16 + 2 * i)) & 3];
  sw[4] = 0;
  const char *s = strcmp(sw, "xyzw") ? sw : 0;
  char v[100];
  if (s) snprintf(v, sizeof v, "%s.%s", reg, s); else snprintf(v, sizeof v, "%s", reg);
  switch ((t >> 24) & 15) {
    case 0: default: snprintf(o, 160, "%s", v); break;
    case 1: snprintf(o, 160, "(-%s)", v); break;
    case 2: snprintf(o, 160, "(%s - 0.5)", v); break;
    case 3: snprintf(o, 160, "(0.5 - %s)", v); break;
    case 4: snprintf(o, 160, "(%s * 2.0 - 1.0)", v); break;
    case 5: snprintf(o, 160, "(1.0 - %s * 2.0)", v); break;
    case 6: snprintf(o, 160, "(1.0 - %s)", v); break;
    case 7: snprintf(o, 160, "(%s * 2.0)", v); break;
    case 8: snprintf(o, 160, "(%s * -2.0)", v); break;
  }
  return o;
}
static int count_params(const uint32_t *p, const uint32_t *end) { int n = 0; while (p + n < end && (p[n] & 0x80000000u)) n++; return n; }

// Vertex shader 1.1. Inputs i0..i15 come from the declaration; outputs are the same varyings the fixed function writes.
static void vs_body(const Shader *sh) {
  const uint32_t *p = sh->code + 1, *end = sh->code + sh->ncode;
  while (p < end) {
    uint32_t op = *p & 0xFFFF;
    if (op == 0xFFFF) break;
    if (op == 0xFFFE) { p += 1 + ((*p >> 16) & 0x7FFF); continue; }
    p++;
    if (op == 0x51) { emit("  c_def%d = vec4(0.0);\n", tok_num(p[0])); p += 5; continue; } // not in Direct3D 8 vertex shaders
    int np = count_params(p, end);
    if (!np) continue;
    uint32_t d = p[0];
    const uint32_t *s = p + 1;
    char dst[32], e[700];
    int n = tok_num(d);
    switch (tok_type(d)) {
      case 0: snprintf(dst, sizeof dst, "r%d", n); break;
      case 3: snprintf(dst, sizeof dst, "a0"); break;
      case 4: snprintf(dst, sizeof dst, "%s", n == 0 ? "oPos" : n == 1 ? "oFog" : "oPts"); break;
      case 5: snprintf(dst, sizeof dst, "oD%d", n & 1); break;
      case 6: snprintf(dst, sizeof dst, "oT%d", n & 7); break;
      default: snprintf(dst, sizeof dst, "r0"); break;
    }
#define S(i) src_of(s[i], 0)
    e[0] = 0;
    switch (op) {
      case 1: snprintf(e, sizeof e, "%s", S(0)); break;
      case 2: snprintf(e, sizeof e, "%s + %s", S(0), S(1)); break;
      case 3: snprintf(e, sizeof e, "%s - %s", S(0), S(1)); break;
      case 4: snprintf(e, sizeof e, "%s * %s + %s", S(0), S(1), S(2)); break;
      case 5: snprintf(e, sizeof e, "%s * %s", S(0), S(1)); break;
      case 6: snprintf(e, sizeof e, "vec4(rcp1(%s.x))", S(0)); break;
      case 7: snprintf(e, sizeof e, "vec4(rsq1(%s.x))", S(0)); break;
      case 8: snprintf(e, sizeof e, "vec4(dot(%s.xyz, %s.xyz))", S(0), S(1)); break;
      case 9: snprintf(e, sizeof e, "vec4(dot(%s, %s))", S(0), S(1)); break;
      case 10: snprintf(e, sizeof e, "min(%s, %s)", S(0), S(1)); break;
      case 11: snprintf(e, sizeof e, "max(%s, %s)", S(0), S(1)); break;
      case 12: snprintf(e, sizeof e, "vec4(lessThan(%s, %s))", S(0), S(1)); break;
      case 13: snprintf(e, sizeof e, "vec4(greaterThanEqual(%s, %s))", S(0), S(1)); break;
      case 14: case 0x4E: snprintf(e, sizeof e, "vec4(exp2(%s.x))", S(0)); break;
      case 15: case 0x4F: snprintf(e, sizeof e, "vec4(log2(max(abs(%s.x), 1e-30)))", S(0)); break;
      case 16: snprintf(e, sizeof e, "lit4(%s)", S(0)); break;
      case 17: snprintf(e, sizeof e, "vec4(1.0, %s.y * %s.y, %s.z, %s.w)", S(0), S(1), S(0), S(1)); break;
      case 19: snprintf(e, sizeof e, "fract(%s)", S(0)); break;
      case 20: case 21: case 22: case 23: case 24: { // matrix rows are consecutive constants
        int rows = op == 20 || op == 22 ? 4 : op == 24 ? 2 : 3, three = op >= 22;
        int o = snprintf(e, sizeof e, "vec4(");
        for (int i = 0; i < 4; i++) {
          if (i >= rows) { o += snprintf(e + o, sizeof e - (size_t)o, "%s0.0", i ? ", " : ""); continue; }
          uint32_t row = (s[1] & ~0x1FFFu) | (uint32_t)(tok_num(s[1]) + i);
          o += snprintf(e + o, sizeof e - (size_t)o, three ? "%sdot(%s.xyz, %s.xyz)" : "%sdot(%s, %s)", i ? ", " : "", S(0), src_of(row, 0));
        }
        snprintf(e + o, sizeof e - (size_t)o, ")");
        break;
      }
      case 0: break;
      default: once("vertex shader instruction", op); break;
    }
#undef S
    if (e[0]) {
      if (tok_type(d) == 3) emit("  a0 = int(floor((%s).x));\n", e);
      else emit("  %s.%s = (%s).%s;\n", dst, mask_of(d), e, mask_of(d));
    }
    p += np;
  }
}
// The stream layout of a vertex shader: where each input register's data is. Returns the number of entries.
typedef struct Elem { uint8_t reg, stream, type; uint16_t offset; } Elem;
static int vs_layout(const Shader *sh, Elem *out) {
  int n = 0, stream = 0;
  uint32_t offset = 0;
  static const uint8_t bytes[8] = {4, 8, 12, 16, 4, 4, 4, 8};
  for (uint32_t i = 0; i < sh->ndecl; i++) {
    uint32_t t = sh->decl[i];
    if (t == 0xFFFFFFFFu) break;
    switch (t >> 29) {
      case 1: stream = (int)(t & 15); offset = 0; break;
      case 2:
        if (t & 0x10000000u) { offset += 4 * ((t >> 16) & 15); break; }
        if (n < 16) { out[n].reg = (uint8_t)(t & 15); out[n].stream = (uint8_t)stream; out[n].type = (uint8_t)((t >> 16) & 7); out[n].offset = (uint16_t)offset; n++; }
        offset += bytes[(t >> 16) & 7];
        break;
      case 4: i += 4 * ((t >> 25) & 15); once("vertex shader declaration constants", t); break;
      default: break;
    }
  }
  return n;
}

// Pixel shaders 1.1 to 1.4.
static void ps_sample(char *o, size_t cap, const Key *k, int stage, const char *coord) {
  if (stage > 7 || !k->has_tex[stage]) snprintf(o, cap, "vec4(0.0, 0.0, 0.0, 1.0)");
  else if (k->cube[stage]) snprintf(o, cap, "texture(u_tex%d, (%s).xyz)", stage, coord);
  else snprintf(o, cap, "texture(u_tex%d, (%s).xy)", stage, coord);
}
static void ps_body(const Shader *sh, const Key *k) {
  const uint32_t *p = sh->code + 1, *end = sh->code + sh->ncode;
  int v14 = (sh->code[0] & 0xFF) >= 4, pads = 0, pad_stage[2] = {0, 0};
  while (p < end) {
    uint32_t op = *p & 0xFFFF;
    if (op == 0xFFFF) break;
    if (op == 0xFFFE) { p += 1 + ((*p >> 16) & 0x7FFF); continue; }
    p++;
    if (op == 0x51) { float f[4]; memcpy(f, p + 1, 16); emit("  c%d = vec4(%.9g, %.9g, %.9g, %.9g);\n", tok_num(p[0]) & 7, f[0], f[1], f[2], f[3]); p += 5; continue; }
    int np = count_params(p, end);
    if (!np) continue;
    uint32_t d = p[0];
    const uint32_t *s = p + 1;
    int n = tok_num(d);
    char dst[16], e[900], smp[300], crd[300];
    snprintf(dst, sizeof dst, "%c%d", "rvct"[tok_type(d) & 3], n);
#define S(i) src_of(s[i], 1)
    e[0] = 0;
    switch (op) {
      case 1: snprintf(e, sizeof e, "%s", S(0)); break;
      case 2: snprintf(e, sizeof e, "%s + %s", S(0), S(1)); break;
      case 3: snprintf(e, sizeof e, "%s - %s", S(0), S(1)); break;
      case 4: snprintf(e, sizeof e, "%s * %s + %s", S(0), S(1), S(2)); break;
      case 5: snprintf(e, sizeof e, "%s * %s", S(0), S(1)); break;
      case 8: snprintf(e, sizeof e, "vec4(dot(%s.xyz, %s.xyz))", S(0), S(1)); break;
      case 9: snprintf(e, sizeof e, "vec4(dot(%s, %s))", S(0), S(1)); break;
      case 18: snprintf(e, sizeof e, "mix(%s, %s, %s)", S(2), S(1), S(0)); break;
      case 0x50: if (v14) snprintf(e, sizeof e, "mix(%s, %s, vec4(greaterThan(%s, vec4(0.5))))", S(2), S(1), S(0));
                 else snprintf(e, sizeof e, "(r0.a > 0.5 ? %s : %s)", S(1), S(2));
                 break;
      case 0x58: snprintf(e, sizeof e, "mix(%s, %s, vec4(greaterThanEqual(%s, vec4(0.0))))", S(2), S(1), S(0)); break;
      case 0x40: // texcoord tn / texcrd rn, tm: the coordinates themselves
        if (np >= 2) emit("  %s = vec4((%s).xyz, 1.0);\n", dst, S(0)); else emit("  t%d = vec4(clamp(v_tc%d.xyz, 0.0, 1.0), 1.0);\n", n, n);
        break;
      case 0x41: emit("  if (any(lessThan(%s.xyz, vec3(0.0)))) discard;\n", v14 ? dst : (snprintf(crd, sizeof crd, "v_tc%d", n), crd)); break;
      case 0x42: // tex tn / texld rn, src
        if (np >= 2) {
          int m = (int)((s[0] >> 24) & 15);
          const char *c0 = src_of(s[0] & ~0x0F000000u, 1);
          if (m == 9) snprintf(crd, sizeof crd, "(%s / max(%s.z, 1e-6))", c0, c0); else if (m == 10) snprintf(crd, sizeof crd, "(%s / max(%s.w, 1e-6))", c0, c0); else snprintf(crd, sizeof crd, "%s", c0);
        } else snprintf(crd, sizeof crd, k->tcxf[n & 7] & 8 ? "(v_tc%d / v_tc%d.w)" : "v_tc%d", n, n);
        ps_sample(smp, sizeof smp, k, n, crd);
        emit("  %s = %s;\n", dst, smp);
        break;
      case 0x43: case 0x44: // texbem: offset the coordinates by another texture's (du, dv) through the stage's 2x2 matrix
        snprintf(crd, sizeof crd, "(v_tc%d.xy + vec2(u_bem[%d].x * %s.x + u_bem[%d].z * %s.y, u_bem[%d].y * %s.x + u_bem[%d].w * %s.y))", n, n & 7, S(0), n & 7, S(0), n & 7, S(0), n & 7, S(0));
        ps_sample(smp, sizeof smp, k, n, crd);
        emit("  %s = %s;\n", dst, smp);
        if (op == 0x44) once("pixel shader texbeml luminance", 0);
        break;
      case 0x45: snprintf(crd, sizeof crd, "%s.wx", S(0)); ps_sample(smp, sizeof smp, k, n, crd); emit("  %s = %s;\n", dst, smp); break;
      case 0x46: snprintf(crd, sizeof crd, "%s.yz", S(0)); ps_sample(smp, sizeof smp, k, n, crd); emit("  %s = %s;\n", dst, smp); break;
      case 0x52: snprintf(crd, sizeof crd, "%s.xyz", S(0)); ps_sample(smp, sizeof smp, k, n, crd); emit("  %s = %s;\n", dst, smp); break;
      case 0x47: case 0x49: // matrix rows built up over two or three stages
        if (pads < 2) { pad_stage[pads] = n; emit("  pad%d = dot(v_tc%d.xyz, %s.xyz);\n", pads, n, S(0)); pads++; }
        break;
      case 0x48: snprintf(crd, sizeof crd, "vec2(pad0, dot(v_tc%d.xyz, %s.xyz))", n, S(0)); ps_sample(smp, sizeof smp, k, n, crd); emit("  %s = %s;\n", dst, smp); pads = 0; break;
      case 0x4A: snprintf(crd, sizeof crd, "vec3(pad0, pad1, dot(v_tc%d.xyz, %s.xyz))", n, S(0)); ps_sample(smp, sizeof smp, k, n, crd); emit("  %s = %s;\n", dst, smp); pads = 0; break;
      case 0x56: emit("  %s = vec4(pad0, pad1, dot(v_tc%d.xyz, %s.xyz), 1.0);\n", dst, n, S(0)); pads = 0; break;
      case 0x4C: case 0x4D: // reflect the eye vector about the per-pixel normal, then look up
        emit("  {\n  vec3 nn = vec3(pad0, pad1, dot(v_tc%d.xyz, %s.xyz));\n", n, S(0));
        if (op == 0x4C) emit("  vec3 ee = %s.xyz;\n", S(1)); else emit("  vec3 ee = vec3(v_tc%d.w, v_tc%d.w, v_tc%d.w);\n", pad_stage[0], pad_stage[1], n);
        ps_sample(smp, sizeof smp, k, n, "(2.0 * dot(nn, ee) / max(dot(nn, nn), 1e-6) * nn - ee)");
        emit("  %s = %s;\n  }\n", dst, smp);
        pads = 0;
        break;
      case 0x55: emit("  %s = vec4(dot(v_tc%d.xyz, %s.xyz));\n", dst, n, S(0)); break;
      case 0x53: snprintf(crd, sizeof crd, "vec2(dot(v_tc%d.xyz, %s.xyz), 0.0)", n, S(0)); ps_sample(smp, sizeof smp, k, n, crd); emit("  %s = %s;\n", dst, smp); break;
      case 0: case 0xFFFD: break;
      default: once("pixel shader instruction", op); break;
    }
#undef S
    if (e[0]) {
      uint32_t shift = (d >> 24) & 15;
      const char *scale = shift == 1 ? " * 2.0" : shift == 2 ? " * 4.0" : shift == 3 ? " * 8.0" : shift == 15 ? " * 0.5" : shift == 14 ? " * 0.25" : "";
      if (d & 0x00100000u) emit("  %s.%s = clamp((%s)%s, 0.0, 1.0).%s;\n", dst, mask_of(d), e, scale, mask_of(d));
      else emit("  %s.%s = clamp((%s)%s, -8.0, 8.0).%s;\n", dst, mask_of(d), e, scale, mask_of(d));
    }
    p += np;
  }
}

static const char *const position_out = // clip space: flip y (row 0 is the top), move by half a pixel, and take z from 0..w to -w..w
  "  gl_Position = vec4(p.x + u_vp.z * 0.5 * p.w, -p.y + u_vp.w * 0.5 * p.w, p.z * 2.0 - p.w, p.w);\n";
static void fog_out(const Key *k, const char *from_vertex) {
  switch (k->fog) {
    case 0: emit("  v_fog = 1.0;\n"); break;
    case 1: emit("  v_fog = %s;\n", from_vertex); break;
    case 2: emit("  v_fog = exp(-depth * u_fogp.z);\n"); break;
    case 3: emit("  v_fog = exp(-(depth * u_fogp.z) * (depth * u_fogp.z));\n"); break;
    default: emit("  v_fog = (u_fogp.y - depth) / max(u_fogp.y - u_fogp.x, 1e-6);\n"); break;
  }
}
static void vertex_source(const Key *k) {
  int nst = k->ps ? 6 : k->stages;
  src_n = 0;
  emit(GLSL_VERSION "uniform vec4 u_vp;\nuniform vec4 u_fogp;\nuniform vec4 u_clip;\nout vec4 v_dif;\nout vec4 v_spc;\nout float v_fog;\nout float v_clip;\n");
  for (int i = 0; i < 8; i++) emit("out vec4 v_tc%d;\n", i);
  if (k->vs) { // one of the game's vertex shaders
    const Shader *sh = &d3d_vshaders[k->vs >> 1];
    Elem el[16];
    int ne = vs_layout(sh, el);
    uint8_t colour[16] = {0};
    for (int i = 0; i < ne; i++) if (el[i].type == 4) colour[el[i].reg] = 1;
    for (int i = 0; i < 16; i++) emit("layout(location=%d) in vec4 in%d;\n", i, i);
    emit("uniform vec4 c[96];\n"
         "float rcp1(float x) { return x == 0.0 ? 1e30 : 1.0 / x; }\nfloat rsq1(float x) { return x == 0.0 ? 1e30 : inversesqrt(abs(x)); }\n"
         "vec4 lit4(vec4 s) { return vec4(1.0, max(s.x, 0.0), s.x > 0.0 ? pow(max(s.y, 0.0), clamp(s.w, -127.9961, 127.9961)) : 0.0, 1.0); }\n"
         "void main() {\n  int a0 = 0;\n  vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0), oFog = vec4(1.0), oPts = vec4(1.0), oD0 = vec4(1.0), oD1 = vec4(0.0);\n");
    for (int i = 0; i < 8; i++) emit("  vec4 oT%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
    for (int i = 0; i < 12; i++) emit("  vec4 r%d = vec4(0.0);\n", i);
    for (int i = 0; i < 16; i++) emit("  vec4 i%d = in%d%s;\n", i, i, colour[i] ? ".bgra" : "");
    vs_body(sh);
    emit("  v_clip = %s;\n", k->clip ? "dot(u_clip, oPos)" : "1.0");
    emit("  vec4 p = oPos;\n  float depth = p.w;\n%s  v_dif = clamp(oD0, 0.0, 1.0);\n  v_spc = clamp(oD1, 0.0, 1.0);\n", position_out);
    for (int i = 0; i < 8; i++) emit("  v_tc%d = oT%d;\n", i, i);
    fog_out(k, "oFog.x");
    emit("}\n");
    return;
  }
  uint32_t fvf = k->fvf, pos = fvf & 0xE;
  int rhw = pos == 4, ntex = (int)((fvf >> 8) & 15), has_n = (fvf & 0x10) != 0, has_d = (fvf & 0x40) != 0, has_s = (fvf & 0x80) != 0;
  emit("layout(location=0) in vec4 a_pos;\nlayout(location=1) in vec3 a_nrm;\nlayout(location=2) in vec4 a_dif;\nlayout(location=3) in vec4 a_spc;\n");
  for (int i = 0; i < 8; i++) emit("layout(location=%d) in vec4 a_tc%d;\n", 4 + i, i);
  emit("uniform mat4 u_wvp;\nuniform mat4 u_wv;\nuniform mat4 u_texmat[8];\nuniform vec4 u_mat[4];\nuniform float u_mpow;\nuniform vec4 u_amb;\n"
       "uniform vec4 u_ldif[8];\nuniform vec4 u_lspc[8];\nuniform vec4 u_lamb[8];\nuniform vec4 u_lpos[8];\nuniform vec4 u_ldir[8];\nuniform vec4 u_latt[8];\nuniform vec4 u_lspot[8];\n"
       "void main() {\n");
  if (rhw) // screen coordinates: x, y in pixels of the target, z in 0..1, 1/w for perspective
    emit("  float depth = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;\n"
         "  gl_Position = vec4((a_pos.x + 0.5 - u_vp.x) * u_vp.z - 1.0, (a_pos.y + 0.5 - u_vp.y) * u_vp.w - 1.0, a_pos.z * 2.0 - 1.0, 1.0) * depth;\n"
         "  vec3 P = vec3(0.0);\n  vec3 N = vec3(0.0);\n");
  else
    emit("  vec4 p = u_wvp * vec4(a_pos.xyz, 1.0);\n  float depth = p.w;\n%s"
         "  vec3 P = (u_wv * vec4(a_pos.xyz, 1.0)).xyz;\n  vec3 N = %s;\n", position_out, has_n ? "normalize(mat3(u_wv) * a_nrm)" : "vec3(0.0)");
  emit("  v_clip = %s;\n", k->clip && !rhw ? "dot(u_clip, vec4(P, 1.0))" : "1.0"); // the plane is given in view space (see gfx_draw)
  emit("  vec4 dif = %s;\n  vec4 spc = %s;\n", has_d ? "a_dif.bgra" : "vec4(1.0)", has_s ? "a_spc.bgra" : "vec4(0.0)");
  if (k->lighting && !rhw) {
    static const char *const names[4] = {"md", "ms", "ma", "me"};
    for (int i = 0; i < 4; i++) {
      int from = k->colorvertex ? k->src[i] : 0;
      emit("  vec4 %s = %s;\n", names[i], from == 1 && has_d ? "dif" : from == 2 && has_s ? "spc" : i == 0 ? "u_mat[0]" : i == 1 ? "u_mat[2]" : i == 2 ? "u_mat[1]" : "u_mat[3]");
    }
    emit("  vec3 la = u_amb.rgb, ld = vec3(0.0), ls = vec3(0.0);\n");
    if (k->nlights) {
      emit("  for (int i = 0; i < %d; i++) {\n    vec3 L;\n    float att = 1.0;\n"
           "    if (u_lpos[i].w == 3.0) L = -u_ldir[i].xyz;\n"
           "    else {\n      L = u_lpos[i].xyz - P;\n      float dist = length(L);\n      L /= max(dist, 1e-6);\n"
           "      att = dist > u_ldir[i].w ? 0.0 : 1.0 / max(u_latt[i].x + u_latt[i].y * dist + u_latt[i].z * dist * dist, 1e-6);\n"
           "      if (u_lpos[i].w == 2.0) att *= pow(clamp((dot(-L, u_ldir[i].xyz) - u_lspot[i].y) / max(u_lspot[i].x - u_lspot[i].y, 1e-6), 0.0, 1.0), u_latt[i].w);\n"
           "    }\n    la += att * u_lamb[i].rgb;\n    float nl = max(dot(N, L), 0.0);\n    ld += att * nl * u_ldif[i].rgb;\n", k->nlights);
      if (k->specular_on) emit("    if (nl > 0.0) ls += att * pow(max(dot(N, normalize(L + normalize(-P))), 0.0), max(u_mpow, 1e-3)) * u_lspc[i].rgb;\n");
      emit("  }\n");
    }
    emit("  dif = vec4(clamp(me.rgb + ma.rgb * la + md.rgb * ld, 0.0, 1.0), md.a);\n  spc = vec4(clamp(ms.rgb * ls, 0.0, 1.0), spc.a);\n");
  }
  emit("  v_dif = dif;\n  v_spc = spc;\n");
  for (int s = 0; s < 8; s++) {
    if (s >= nst) { emit("  v_tc%d = vec4(0.0, 0.0, 0.0, 1.0);\n", s); continue; }
    int idx = k->tci[s] & 7, count = k->tcxf[s] & 7, size = idx < ntex ? "\2\3\4\1"[(fvf >> (16 + 2 * idx)) & 3] : 0;
    char in[64];
    if (k->tcgen[s] == 1) snprintf(in, sizeof in, "vec4(N, 1.0)");
    else if (k->tcgen[s] == 2) snprintf(in, sizeof in, "vec4(P, 1.0)");
    else if (k->tcgen[s] == 3) snprintf(in, sizeof in, "vec4(reflect(normalize(P), N), 1.0)");
    else if (!count || size == 0 || size == 4) snprintf(in, sizeof in, "a_tc%d", idx);
    else if (size == 1) snprintf(in, sizeof in, "vec4(a_tc%d.x, 1.0, 0.0, 0.0)", idx); // Direct3D puts the 1 right after the last coordinate
    else if (size == 2) snprintf(in, sizeof in, "vec4(a_tc%d.xy, 1.0, 0.0)", idx);
    else snprintf(in, sizeof in, "vec4(a_tc%d.xyz, 1.0)", idx);
    if (!count) { emit("  v_tc%d = %s;\n", s, in); continue; }
    emit("  { vec4 t = u_texmat[%d] * %s;\n", s, in);
    if (k->tcxf[s] & 8) emit("  v_tc%d = vec4(t.xyz, t.%c); }\n", s, "xxyzw"[count]); // the last coordinate divides the others
    else emit("  v_tc%d = vec4(t.xyz, 1.0); }\n", s);
  }
  fog_out(k, "spc.a");
  emit("}\n");
}
static void fragment_source(const Key *k) {
  int nst = k->ps ? 6 : k->stages;
  src_n = 0;
  emit(GLSL_VERSION "in vec4 v_dif;\nin vec4 v_spc;\nin float v_fog;\nin float v_clip;\nuniform vec4 u_tfactor;\nuniform float u_alpharef;\nuniform vec4 u_fogc;\nuniform vec4 pc[8];\nuniform vec4 u_bem[8];\nout vec4 o_colour;\n");
  for (int i = 0; i < 8; i++) emit("in vec4 v_tc%d;\n", i);
  for (int i = 0; i < nst; i++) if (k->has_tex[i]) emit("uniform %s u_tex%d;\n", k->cube[i] ? "samplerCube" : "sampler2D", i);
  emit("void main() {\n  vec4 cur = v_dif;\n  vec4 tmp = vec4(0.0);\n");
  if (k->clip) emit("  if (v_clip < 0.0) discard;\n"); // WebGL 2 has no clip distances, so cut per pixel
  if (k->ps) {
    emit("  vec4 v0 = v_dif, v1 = v_spc;\n  float pad0 = 0.0, pad1 = 0.0;\n");
    for (int i = 0; i < 6; i++) emit("  vec4 r%d = vec4(0.0), t%d = v_tc%d;\n", i, i, i);
    for (int i = 0; i < 8; i++) emit("  vec4 c%d = pc[%d];\n", i, i);
    ps_body(&d3d_pshaders[k->ps >> 1], k);
    emit("  cur = clamp(r0, 0.0, 1.0);\n");
  } else {
    for (int s = 0; s < k->stages; s++) {
      if (!k->has_tex[s]) emit("  vec4 tex%d = vec4(1.0);\n", s); // a stage without a texture reads as white
      else if (k->cube[s]) emit("  vec4 tex%d = texture(u_tex%d, v_tc%d.xyz);\n", s, s, s);
      else if (k->tcxf[s] & 8) emit("  vec4 tex%d = texture(u_tex%d, v_tc%d.xy / v_tc%d.w);\n", s, s, s, s);
      else emit("  vec4 tex%d = texture(u_tex%d, v_tc%d.xy);\n", s, s, s);
      const char *dst = k->result_temp[s] ? "tmp" : "cur";
      emit("  {\n  vec4 r = %s;\n", dst);
      emit_op("r", "rgb", k->op[s][0], k, s, 0);
      if (k->op[s][1] != 1) emit_op("r", "a", k->op[s][1], k, s, 1);
      emit("  %s = r;\n  }\n", dst);
    }
    if (k->spec_add) emit("  cur.rgb += v_spc.rgb;\n");
  }
  static const char *const cmp[9] = {0, "true", ">=", "!=", ">", "<=", "==", "<", 0}; // discard when the test fails
  if (k->alpha_func == 1) emit("  discard;\n");
  else if (k->alpha_func >= 2 && k->alpha_func <= 7) emit("  if (cur.a %s u_alpharef) discard;\n", cmp[k->alpha_func]);
  if (k->fog) emit("  cur.rgb = mix(u_fogc.rgb, cur.rgb, clamp(v_fog, 0.0, 1.0));\n");
  emit("  o_colour = cur;\n}\n");
}
static Program *program_for(const Key *k) {
  static int hash[4096]; // index + 1 into programs
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < sizeof *k; i++) h = (h ^ ((const uint8_t *)k)[i]) * 16777619u;
  for (uint32_t i = h & 4095;; i = (i + 1) & 4095) {
    if (!hash[i]) {
      if (program_n == 1024) { fprintf(stderr, "gfx: too many shader combinations\n"); exit(2); }
      hash[i] = program_n + 1;
      break;
    }
    if (!memcmp(&programs[hash[i] - 1].key, k, sizeof *k)) return &programs[hash[i] - 1];
  }
  Program *p = &programs[program_n++];
  p->key = *k;
  vertex_source(k);
  GLuint vs = compile(GL_VERTEX_SHADER, src);
  fragment_source(k);
  GLuint fs = compile(GL_FRAGMENT_SHADER, src);
  p->id = glCreateProgram();
  glAttachShader(p->id, vs);
  glAttachShader(p->id, fs);
  glLinkProgram(p->id);
  GLint ok;
  glGetProgramiv(p->id, GL_LINK_STATUS, &ok);
  if (!ok) { char log[2000]; glGetProgramInfoLog(p->id, sizeof log, 0, log); fprintf(stderr, "gfx: program failed to link: %s\n", log); exit(2); }
  glUseProgram(p->id);
  for (int i = 0; i < 8; i++) { char n[16]; snprintf(n, sizeof n, "u_tex%d", i); GLint l = glGetUniformLocation(p->id, n); if (l >= 0) glUniform1i(l, i); }
#define U(name) p->name = glGetUniformLocation(p->id, #name)
  U(u_vp); U(u_wvp); U(u_wv); U(u_tfactor); U(u_alpharef); U(u_fogc); U(u_fogp); U(u_texmat); U(u_bem); U(u_clip); U(u_mat); U(u_mpow); U(u_amb);
  U(u_ldif); U(u_lspc); U(u_lamb); U(u_lpos); U(u_ldir); U(u_latt); U(u_lspot);
#undef U
  p->u_c = glGetUniformLocation(p->id, "c");
  p->u_pc = glGetUniformLocation(p->id, "pc");
  return p;
}

// ---- state ---------------------------------------------------------------------------------------------------
static GLenum blend(uint32_t b) {
  switch (b) {
    case 1: return GL_ZERO; case 2: return GL_ONE; case 3: return GL_SRC_COLOR; case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA; case 6: return GL_ONE_MINUS_SRC_ALPHA; case 7: return GL_DST_ALPHA; case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return GL_DST_COLOR; case 10: return GL_ONE_MINUS_DST_COLOR; case 11: return GL_SRC_ALPHA_SATURATE;
  }
  once("blend factor", b);
  return GL_ONE;
}
// Render targets: one framebuffer object per (colour surface, depth surface) pair the game uses.
static struct Target { int rt, ds; GLuint fbo; } targets[64];
static int target_n, cur_w, cur_h;
static void targets_drop(void) {
  for (int i = 0; i < target_n; i++) glDeleteFramebuffers(1, &targets[i].fbo);
  target_n = 0;
}
static GLuint target_fbo(int rt, int ds) {
  cur_w = (int)d3d_res[rt].w; cur_h = (int)d3d_res[rt].h;
  if (rt == d3d_st.backbuffer && (ds == d3d_st.depth || ds < 0)) return fbo; // without a depth buffer the depth test is off anyway
  for (int i = 0; i < target_n; i++) if (targets[i].rt == rt && targets[i].ds == ds) return targets[i].fbo;
  if (target_n == 64) targets_drop();
  struct Target *t = &targets[target_n++];
  t->rt = rt; t->ds = ds;
  glGenFramebuffers(1, &t->fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
  Res *s = &d3d_res[rt];
  if (rt == d3d_st.backbuffer) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_colour, 0);
  else if (s->parent >= 0) { // a level of a texture
    Res *tex = &d3d_res[s->parent];
    int sub = 0, n = (int)(tex->levels * (tex->kind == K_CUBE ? 6 : 1));
    while (sub < n && tex->subs[sub] != rt) sub++;
    GLuint id = texture_for(s->parent);
    if (tex->kind == K_CUBE) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)(sub / (int)tex->levels), id, sub % (int)tex->levels);
    else glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, id, sub);
  } else { // a render target surface of its own
    GLRes *g = glres_at(rt);
    if (!g->valid) {
      glGenTextures(1, &g->id); g->valid = 1; g->tag = 1;
      glBindTexture(GL_TEXTURE_2D, g->id);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)s->w, (GLsizei)s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->id, 0);
  }
  if (ds == d3d_st.depth) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fbo_depth);
  else if (ds >= 0) {
    GLRes *g = glres_at(ds);
    if (!g->valid) {
      glGenRenderbuffers(1, &g->id); g->valid = 1; g->tag = 4;
      glBindRenderbuffer(GL_RENDERBUFFER, g->id);
      glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)d3d_res[ds].w, (GLsizei)d3d_res[ds].h);
    }
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g->id);
  }
  GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  if (st != GL_FRAMEBUFFER_COMPLETE) once("incomplete render target", st);
  return t->fbo;
}
static void bind_target(void) { glBindFramebuffer(GL_FRAMEBUFFER, target_fbo(d3d_st.rt, d3d_st.ds)); }
static void viewport(uint32_t vp[6]) {
  memcpy(vp, d3d_dev.viewport, 24);
  if (!vp[2] || !vp[3]) { vp[0] = vp[1] = 0; vp[2] = (uint32_t)cur_w; vp[3] = (uint32_t)cur_h; }
}
static GLenum stencil_op(uint32_t o) {
  switch (o) { case 2: return GL_ZERO; case 3: return GL_REPLACE; case 4: return GL_INCR; case 5: return GL_DECR; case 6: return GL_INVERT; case 7: return GL_INCR_WRAP; case 8: return GL_DECR_WRAP; }
  return GL_KEEP;
}
static void apply_state(void) {
  const uint32_t *r = d3d_dev.rs;
  uint32_t vp[6];
  float minz, maxz;
  bind_target();
  viewport(vp);
  memcpy(&minz, &vp[4], 4); memcpy(&maxz, &vp[5], 4);
  glViewport((GLint)vp[0], (GLint)vp[1], (GLsizei)vp[2], (GLsizei)vp[3]);
#ifdef __EMSCRIPTEN__
  glDepthRangef(minz, maxz);
#else
  glDepthRange(minz, maxz);
#endif
  if (r[7] && d3d_st.ds >= 0) { glEnable(GL_DEPTH_TEST); glDepthFunc(GL_NEVER + (r[23] ? r[23] - 1 : 7)); glDepthMask(r[14] != 0); }
  else glDisable(GL_DEPTH_TEST); // also means no depth writes, as in Direct3D
  if (r[47]) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(-(float)r[47], -(float)r[47]); } else glDisable(GL_POLYGON_OFFSET_FILL);
  if (r[27]) {
    glEnable(GL_BLEND);
    uint32_t sb = r[19], db = r[20];
    if (sb == 12) { sb = 5; db = 6; } else if (sb == 13) { sb = 6; db = 5; } // "both" factors set source and destination
    glBlendFunc(blend(sb), blend(db));
    uint32_t op = r[171];
    glBlendEquation(op == 2 ? GL_FUNC_SUBTRACT : op == 3 ? GL_FUNC_REVERSE_SUBTRACT : op == 4 ? GL_MIN : op == 5 ? GL_MAX : GL_FUNC_ADD);
  } else glDisable(GL_BLEND);
  if (r[22] == 2 || r[22] == 3) { glEnable(GL_CULL_FACE); glFrontFace(GL_CCW); glCullFace(r[22] == 3 ? GL_BACK : GL_FRONT); }
  else glDisable(GL_CULL_FACE);
  glColorMask((r[168] & 1) != 0, (r[168] & 2) != 0, (r[168] & 4) != 0, (r[168] & 8) != 0);
  glDisable(GL_SCISSOR_TEST);
  if (r[52] && d3d_st.ds >= 0) {
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_NEVER + (r[56] ? r[56] - 1 : 7), (GLint)r[57], r[58]);
    glStencilOp(stencil_op(r[53]), stencil_op(r[54]), stencil_op(r[55]));
    glStencilMask(r[59]);
  } else glDisable(GL_STENCIL_TEST);
  if (r[152] & ~1u) once("clip planes beyond the first", r[152]);
}

void gfx_clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t colour, float z, uint32_t stencil) {
  if (!init()) return;
  uint32_t vp[6];
  bind_target();
  viewport(vp);
  glColorMask(1, 1, 1, 1);
  glDepthMask(1);
  glStencilMask(0xFF);
  glClearColor(((colour >> 16) & 255) / 255.0f, ((colour >> 8) & 255) / 255.0f, (colour & 255) / 255.0f, (colour >> 24) / 255.0f);
#ifdef __EMSCRIPTEN__
  glClearDepthf(z);
#else
  glClearDepth(z);
#endif
  glClearStencil((GLint)stencil);
  GLbitfield mask = (flags & 1 ? GL_COLOR_BUFFER_BIT : 0) | (d3d_st.ds >= 0 ? (flags & 2 ? GL_DEPTH_BUFFER_BIT : 0) | (flags & 4 ? GL_STENCIL_BUFFER_BIT : 0) : 0);
  glEnable(GL_SCISSOR_TEST);
  if (!count || !rects) { glScissor((GLint)vp[0], (GLint)vp[1], (GLsizei)vp[2], (GLsizei)vp[3]); glClear(mask); }
  for (uint32_t i = 0; rects && i < count; i++) {
    uint32_t q = rects + 16 * i;
    glScissor((GLint)r32(q), (GLint)r32(q + 4), (GLsizei)(r32(q + 8) - r32(q)), (GLsizei)(r32(q + 12) - r32(q + 4)));
    glClear(mask);
  }
  glDisable(GL_SCISSOR_TEST);
}

// ---- drawing -------------------------------------------------------------------------------------------------
static void matmul(float *o, const float *a, const float *b) { // o = a * b, row-major as Direct3D stores them
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++) o[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j] + a[4 * i + 3] * b[12 + j];
}
// MP2_GLERR=1: ask the graphics library after every draw whether it refused it (slow; a browser refuses more than a desktop does).
static void glerr(const DrawCall *d, const Key *k) {
  static int on = -1, said;
  if (on < 0) on = getenv("MP2_GLERR") != 0;
  if (!on) return;
  GLenum e = glGetError();
  if (e && said < 40 && ++said)
    fprintf(stderr, "gfx: draw refused (%x) frame %u: kind %d vs %x fvf %x ps %x prims %u first %u nverts %u stride %u base %u stages %d tex %d%d%d%d cube %d%d%d%d\n", e, d3d8_frame, d->kind, k->vs, k->fvf, k->ps,
            d->prims, d->first, d->nverts, d->stride, d3d_st.base_index, k->stages, k->has_tex[0], k->has_tex[1], k->has_tex[2], k->has_tex[3], k->cube[0], k->cube[1], k->cube[2], k->cube[3]);
}
static void probe(const DrawCall *d, const Key *k) { // MP2_PROBE=x,y,secs: for one frame after `secs`, each draw that changes that pixel
  static int on = -1, px, py, secs; static uint32_t frame; static uint8_t last[4]; static int nth;
  if (on < 0) { const char *e = getenv("MP2_PROBE"); on = e && sscanf(e, "%d,%d,%d", &px, &py, &secs) == 3; }
  if (!on) return;
  if (!frame) { if ((int)(SDL_GetTicks() / 1000) < secs) return; frame = d3d8_frame + 1; }
  if (d3d8_frame < frame) return;
  if (d3d8_frame > frame) { on = 0; return; }
  nth++;
  uint8_t c[4] = {0};
  glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
  const uint32_t *r = d3d_dev.rs;
  if (memcmp(c, last, 4) || nth == 1)
    fprintf(stderr, "probe: #%d rt %d -> %02x%02x%02x%02x kind %d vs %x fvf %x ps %x prims %u nverts %u stages %d tex %d %d %d %d z %u zw %u zf %u blend %u %u/%u sten %u clip %x cull %u ab %u\n", nth, d3d_st.rt, c[0], c[1], c[2], c[3],
            d->kind, k->vs, k->fvf, k->ps, d->prims, d->nverts, k->stages, d3d_st.tex[0], d3d_st.tex[1], d3d_st.tex[2], d3d_st.tex[3], r[7], r[14], r[23], r[27], r[19], r[20], r[52], r[152], r[22], r[15]);
  memcpy(last, c, 4);
}
static int invert(float *o, const float *m) { // 4x4 inverse by Gauss-Jordan; 0 if the matrix has none
  float a[4][8];
  for (int i = 0; i < 4; i++) for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[4 * i + j] : (j - 4 == i);
  for (int c = 0; c < 4; c++) {
    int best = c;
    for (int r = c + 1; r < 4; r++) if (fabsf(a[r][c]) > fabsf(a[best][c])) best = r;
    if (fabsf(a[best][c]) < 1e-12f) return 0;
    for (int j = 0; j < 8; j++) { float t = a[c][j]; a[c][j] = a[best][j]; a[best][j] = t; }
    float d = 1 / a[c][c];
    for (int j = 0; j < 8; j++) a[c][j] *= d;
    for (int r = 0; r < 4; r++) if (r != c) { float f = a[r][c]; for (int j = 0; j < 8; j++) a[r][j] -= f * a[c][j]; }
  }
  for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) o[4 * i + j] = a[i][j + 4];
  return 1;
}
static GLuint buffer_for(int i, GLenum target) {
  Res *b = &d3d_res[i];
  GLRes *g = glres_at(i);
  if (!g->valid) { glGenBuffers(1, &g->id); g->valid = 1; g->tag = 3; g->version = ~b->version; }
  glBindBuffer(target, g->id);
  if (g->version != b->version) {
    g->version = b->version;
    if (b->mem) glBufferData(target, (GLsizeiptr)b->size, MEM + b->mem, GL_DYNAMIC_DRAW);
    else glBufferData(target, (GLsizeiptr)b->size, 0, GL_DYNAMIC_DRAW);
  }
  return g->id;
}
static void light_uniforms(const Program *p, const Key *k) {
  float dif[8][4], spc[8][4], amb[8][4], pos[8][4], dir[8][4], att[8][4], spot[8][4];
  const float *V = d3d_dev.xf[2];
  int n = 0;
  for (int i = 0; i < 64 && n < k->nlights; i++) {
    const Light *l = &d3d_dev.lights[i];
    if (!l->used || !l->on) continue;
    uint32_t type;
    float f[25];
    memcpy(&type, l->data, 4); memcpy(f, l->data + 4, 100); // diffuse 0, specular 4, ambient 8, position 12, direction 15, range 18, falloff 19, attenuation 20, theta 23, phi 24
    memcpy(dif[n], f, 16); memcpy(spc[n], f + 4, 16); memcpy(amb[n], f + 8, 16);
    for (int j = 0; j < 3; j++) pos[n][j] = f[12] * V[j] + f[13] * V[4 + j] + f[14] * V[8 + j] + V[12 + j];
    pos[n][3] = (float)type;
    float d[3], len = 0;
    for (int j = 0; j < 3; j++) { d[j] = f[15] * V[j] + f[16] * V[4 + j] + f[17] * V[8 + j]; len += d[j] * d[j]; }
    len = len > 0 ? 1.0f / sqrtf(len) : 0;
    for (int j = 0; j < 3; j++) dir[n][j] = d[j] * len;
    dir[n][3] = f[18];
    att[n][0] = f[20]; att[n][1] = f[21]; att[n][2] = f[22]; att[n][3] = f[19];
    spot[n][0] = cosf(f[23] * 0.5f); spot[n][1] = cosf(f[24] * 0.5f); spot[n][2] = spot[n][3] = 0;
    n++;
  }
  if (!n) return;
  glUniform4fv(p->u_ldif, n, dif[0]); glUniform4fv(p->u_lspc, n, spc[0]); glUniform4fv(p->u_lamb, n, amb[0]); glUniform4fv(p->u_lpos, n, pos[0]);
  glUniform4fv(p->u_ldir, n, dir[0]); glUniform4fv(p->u_latt, n, att[0]); glUniform4fv(p->u_lspot, n, spot[0]);
}
static GLenum bind_texture(int stage, int res) { // returns the GL target, or 0
  Res *t = &d3d_res[res];
  if (t->kind != K_TEXTURE && t->kind != K_CUBE) { once("texture kind", t->kind); return 0; }
  glActiveTexture(GL_TEXTURE0 + (GLenum)stage);
  if (!texture_for(res)) return 0;
  GLenum target = t->kind == K_CUBE ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
  sampler(target, (uint32_t)stage, t->levels > 1 && ((t->usage & 1) == 0) && d3d_res[t->subs[1]].mem);
  return target;
}

void gfx_draw(const DrawCall *d) {
  if (!init()) return;
  uint32_t vsh = d3d_st.vshader, fvf = vsh & 1 ? 0 : vsh;
  const uint32_t *r = d3d_dev.rs;
  if ((vsh & 1) && ((vsh >> 1) >= (uint32_t)d3d_vshader_n || !d3d_vshaders[vsh >> 1].live)) { once("vertex shader not present", vsh); return; }
  if (d3d_st.pshader && ((d3d_st.pshader >> 1) >= (uint32_t)d3d_pshader_n || !d3d_pshaders[d3d_st.pshader >> 1].live)) { once("pixel shader not present", d3d_st.pshader); return; }
  uint32_t pos = fvf & 0xE;
  if (!(vsh & 1) && pos > 4 && r[151]) once("vertex blending", r[151]);

  // what the shaders must do
  Key k;
  memset(&k, 0, sizeof k);
  k.vs = vsh & 1 ? vsh : 0;
  k.fvf = fvf;
  k.ps = d3d_st.pshader;
  int nlights = 0;
  if (!k.vs && pos != 4 && r[137]) {
    k.lighting = 1;
    for (int i = 0; i < 64 && nlights < 8; i++) if (d3d_dev.lights[i].used && d3d_dev.lights[i].on) nlights++;
    k.nlights = (uint8_t)nlights;
    k.colorvertex = r[141] != 0;
    k.src[0] = (uint8_t)r[145]; k.src[1] = (uint8_t)r[146]; k.src[2] = (uint8_t)r[147]; k.src[3] = (uint8_t)r[148];
    k.specular_on = r[29] != 0;
  }
  if (r[28]) { uint32_t mode = r[35] ? r[35] : k.vs ? 0 : r[140]; k.fog = (uint8_t)(mode ? mode + 1 : 1); }
  k.alpha_func = r[15] ? (uint8_t)r[25] : 8;
  int nst = k.ps ? 6 : 8;
  for (int s = 0; s < nst; s++) {
    const uint32_t *t = d3d_dev.tss[s];
    if (!k.ps) {
      if (t[1] <= 1) break; // COLOROP disable ends the cascade
      k.stages = (uint8_t)(s + 1);
      k.op[s][0] = (uint8_t)t[1]; k.op[s][1] = (uint8_t)t[4];
      k.arg[s][0] = (uint8_t)t[2]; k.arg[s][1] = (uint8_t)t[3]; k.arg[s][2] = (uint8_t)t[26];
      k.arg[s][3] = (uint8_t)t[5]; k.arg[s][4] = (uint8_t)t[6]; k.arg[s][5] = (uint8_t)t[27];
      k.result_temp[s] = t[28] == 5;
    }
    if (d3d_st.tex[s] >= 0) {
      int kind = d3d_res[d3d_st.tex[s]].kind;
      k.has_tex[s] = kind == K_TEXTURE || kind == K_CUBE;
      k.cube[s] = kind == K_CUBE;
      if (!k.has_tex[s]) once("texture kind", (uint32_t)kind);
    }
    if (!k.vs) {
      k.tci[s] = (uint8_t)(t[11] & 7);
      k.tcgen[s] = (uint8_t)((t[11] >> 16) & 3);
      uint32_t count = t[24] & 0xFF;
      if (count > 4) count = 0;
      k.tcxf[s] = (uint8_t)(count | ((t[24] & 256) && count ? 8 : 0));
    } else if (t[24] & 256) k.tcxf[s] = 8;
  }
  k.spec_add = !k.ps && r[29] != 0;
  k.clip = (r[152] & 1) && (k.vs || pos != 4);
  Program *p = program_for(&k);
  apply_state();
  glUseProgram(p->id);
  uint32_t vp[6];
  viewport(vp);
  if (!k.vs && pos == 4) glUniform4f(p->u_vp, (float)vp[0], (float)vp[1], 2.0f / (float)vp[2], 2.0f / (float)vp[3]);
  else glUniform4f(p->u_vp, 0, 0, 2.0f / (float)vp[2], 2.0f / (float)vp[3]);
  if (k.clip) { // with a vertex shader the plane is already in clip space; otherwise it is in world space and goes to view space
    const float *w = d3d_dev.clip[0];
    float pl[4] = {w[0], w[1], w[2], w[3]}, vpm[16], inv[16];
    if (!k.vs) {
      memcpy(vpm, d3d_dev.xf[2], sizeof vpm); // view space: a plane through clip space loses its precision to the projection
      if (invert(inv, vpm)) for (int i = 0; i < 4; i++) pl[i] = inv[4 * i] * w[0] + inv[4 * i + 1] * w[1] + inv[4 * i + 2] * w[2] + inv[4 * i + 3] * w[3];
    }
    glUniform4f(p->u_clip, pl[0], pl[1], pl[2], pl[3]);
    { static int n; if (getenv("MP2_GLERR") && n < 12) { n++; fprintf(stderr, "gfx: clip vs %d world %g %g %g %g -> %g %g %g %g loc %d rs152 %x\n", (int)k.vs, w[0], w[1], w[2], w[3], pl[0], pl[1], pl[2], pl[3], (int)p->u_clip, r[152]); } }
  }
  if (k.vs) glUniform4fv(p->u_c, 96, d3d_st.vconst[0]);
  else if (pos != 4) {
    float wv[16], wvp[16];
    matmul(wv, d3d_dev.xf[256], d3d_dev.xf[2]); // world * view
    matmul(wvp, wv, d3d_dev.xf[3]);             // * projection
    glUniformMatrix4fv(p->u_wvp, 1, GL_FALSE, wvp); // Direct3D rows become GL columns, so "matrix * vector" in the shader is "vector * matrix" in Direct3D
    glUniformMatrix4fv(p->u_wv, 1, GL_FALSE, wv);
    if (k.lighting) {
      float m[4][4], power;
      memcpy(m, d3d_dev.material, 64); memcpy(&power, d3d_dev.material + 64, 4); // diffuse, ambient, specular, emissive
      glUniform4fv(p->u_mat, 4, m[0]);
      glUniform1f(p->u_mpow, power);
      glUniform4f(p->u_amb, ((r[139] >> 16) & 255) / 255.0f, ((r[139] >> 8) & 255) / 255.0f, (r[139] & 255) / 255.0f, 1);
      light_uniforms(p, &k);
    }
  }
  if (!k.vs && p->u_texmat >= 0) glUniformMatrix4fv(p->u_texmat, 8, GL_FALSE, d3d_dev.xf[16]);
  if (k.ps) {
    glUniform4fv(p->u_pc, 8, d3d_st.pconst[0]);
    if (p->u_bem >= 0) { float b[8][4]; for (int s = 0; s < 8; s++) memcpy(b[s], &d3d_dev.tss[s][7], 16); glUniform4fv(p->u_bem, 8, b[0]); }
  }
  if (k.fog) {
    float fp[3];
    memcpy(fp, &r[36], 8); memcpy(fp + 2, &r[38], 4);
    glUniform4f(p->u_fogc, ((r[34] >> 16) & 255) / 255.0f, ((r[34] >> 8) & 255) / 255.0f, (r[34] & 255) / 255.0f, 1);
    glUniform4f(p->u_fogp, fp[0], fp[1], fp[2], 0);
  }
  uint32_t tf = r[60];
  glUniform4f(p->u_tfactor, ((tf >> 16) & 255) / 255.0f, ((tf >> 8) & 255) / 255.0f, (tf & 255) / 255.0f, (tf >> 24) / 255.0f);
  glUniform1f(p->u_alpharef, (r[24] & 255) / 255.0f);
  for (int s = 0; s < 8; s++) if (k.has_tex[s] && (k.ps || s < k.stages)) bind_texture(s, d3d_st.tex[s]);

  // vertices
  uint32_t nv = 0;
  GLenum mode = GL_TRIANGLES;
  switch (d->type) {
    case 1: mode = GL_POINTS; nv = d->prims; break;
    case 2: mode = GL_LINES; nv = d->prims * 2; break;
    case 3: mode = GL_LINE_STRIP; nv = d->prims + 1; break;
    case 4: mode = GL_TRIANGLES; nv = d->prims * 3; break;
    case 5: mode = GL_TRIANGLE_STRIP; nv = d->prims + 2; break;
    case 6: mode = GL_TRIANGLE_FAN; nv = d->prims + 2; break;
    default: once("primitive type", d->type); return;
  }
  int indexed = d->kind == DRAW_INDEXED || d->kind == DRAW_INDEXED_UP, user = d->kind == DRAW_UP || d->kind == DRAW_INDEXED_UP;
  static uint32_t enabled; // attribute arrays switched on by the last draw
  uint32_t want = 0;
#define ATTR(loc, n, type, norm, stride, offset) do { glEnableVertexAttribArray((GLuint)(loc)); glVertexAttribPointer((GLuint)(loc), (n), (type), (norm), (GLsizei)(stride), (void *)(uintptr_t)(offset)); want |= 1u << (loc); } while (0)
  if (user) {
    uint32_t count = indexed ? d->min_index + d->nverts : nv;
    glBindBuffer(GL_ARRAY_BUFFER, stream_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(count * d->stride), MEM + d->data, GL_STREAM_DRAW);
  }
  if (k.vs) {
    Elem el[16];
    int ne = vs_layout(&d3d_vshaders[k.vs >> 1], el);
    int bound = -1;
    for (int i = 0; i < ne; i++) {
      int s = el[i].stream;
      uint32_t stride, o = el[i].offset;
      if (user) { if (s) continue; stride = d->stride; }
      else {
        if (d3d_st.vb[s] < 0) continue;
        stride = d3d_st.stride[s];
        if (bound != s) { buffer_for(d3d_st.vb[s], GL_ARRAY_BUFFER); bound = s; }
        if (indexed) o += d3d_st.base_index * stride;
      }
      switch (el[i].type) {
        case 0: case 1: case 2: case 3: ATTR(el[i].reg, el[i].type + 1, GL_FLOAT, GL_FALSE, stride, o); break;
        case 4: ATTR(el[i].reg, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, o); break;
        case 5: ATTR(el[i].reg, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, o); break;
        case 6: ATTR(el[i].reg, 2, GL_SHORT, GL_FALSE, stride, o); break;
        default: ATTR(el[i].reg, 4, GL_SHORT, GL_FALSE, stride, o); break;
      }
    }
  } else {
    uint32_t stride, base = 0; // base: byte offset of vertex 0 in the bound buffer
    if (user) stride = d->stride;
    else {
      if (d3d_st.vb[0] < 0) return;
      stride = d3d_st.stride[0];
      buffer_for(d3d_st.vb[0], GL_ARRAY_BUFFER);
      if (indexed) base = d3d_st.base_index * stride;
    }
    { // where this lands on screen (top-left corner), so a scripted click can follow the game's pointer
      uint32_t va = 0, n = nv;
      if (user) va = d->data + (indexed ? d->min_index * stride : 0);
      else if (d3d_res[d3d_st.vb[0]].mem) va = d3d_res[d3d_st.vb[0]].mem + base + (indexed ? d->min_index : d->first) * stride;
      if (indexed) n = d->nverts;
      float mnx = 1e9f, mny = 1e9f;
      for (uint32_t i = 0; va && i < n && i < 16 && d3d_st.rt == d3d_st.backbuffer; i++) {
        float v[3], x, y;
        memcpy(v, MEM + va + i * stride, 12);
        if (pos == 4) { x = v[0]; y = v[1]; }
        else {
          float wv[16], m[16];
          matmul(wv, d3d_dev.xf[256], d3d_dev.xf[2]); matmul(m, wv, d3d_dev.xf[3]);
          float cx = v[0] * m[0] + v[1] * m[4] + v[2] * m[8] + m[12], cy = v[0] * m[1] + v[1] * m[5] + v[2] * m[9] + m[13], cw = v[0] * m[3] + v[1] * m[7] + v[2] * m[11] + m[15];
          if (cw == 0) continue;
          x = (float)vp[0] + (cx / cw * 0.5f + 0.5f) * (float)vp[2]; y = (float)vp[1] + (0.5f - cy / cw * 0.5f) * (float)vp[3];
        }
        if (x < mnx) mnx = x;
        if (y < mny) mny = y;
      }
      if (mnx < 1e8f) { last_x = mnx; last_y = mny; }
    }
    uint32_t o = base;
    ATTR(0, pos == 4 ? 4 : 3, GL_FLOAT, GL_FALSE, stride, o);
    o += pos == 4 ? 16 : pos == 2 ? 12 : 12 + 4 * ((pos - 4) / 2); // blend weights follow the position
    if (fvf & 0x10) { ATTR(1, 3, GL_FLOAT, GL_FALSE, stride, o); o += 12; }
    if (fvf & 0x20) o += 4;  // point size
    if (fvf & 0x40) { ATTR(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, o); o += 4; }
    if (fvf & 0x80) { ATTR(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, o); o += 4; }
    for (uint32_t t = 0; t < ((fvf >> 8) & 15) && t < 8; t++) {
      static const int sizes[4] = {2, 3, 4, 1};
      int n = sizes[(fvf >> (16 + 2 * t)) & 3];
      ATTR(4 + t, n, GL_FLOAT, GL_FALSE, stride, o);
      o += 4 * (uint32_t)n;
    }
  }
#undef ATTR
  for (uint32_t i = 0; i < 16; i++) if ((enabled & ~want) & (1u << i)) glDisableVertexAttribArray(i);
  enabled = want;
  if (!indexed) { glDrawArrays(mode, user ? 0 : (GLint)d->first, (GLsizei)nv); glerr(d, &k); probe(d, &k); return; }
  if (d->kind == DRAW_INDEXED_UP) {
    uint32_t isz = d->index_format == 102 ? 4 : 2;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, stream_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(nv * isz), MEM + d->index_data, GL_STREAM_DRAW);
    glDrawElements(mode, (GLsizei)nv, isz == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, 0);
  } else {
    if (d3d_st.ib < 0) return;
    uint32_t isz = d3d_res[d3d_st.ib].format == 102 ? 4 : 2;
    buffer_for(d3d_st.ib, GL_ELEMENT_ARRAY_BUFFER);
    glDrawElements(mode, (GLsizei)nv, isz == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)(uintptr_t)(d->first * isz));
  }
  glerr(d, &k);
  probe(d, &k);
}
