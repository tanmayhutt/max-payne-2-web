// Drawing back end: turns the recorded Direct3D 8 state into OpenGL calls.
// It keeps to what WebGL 2 also has (OpenGL ES 3.0), so the same code can draw in a browser later.
//
// Conventions. Everything is drawn into an off-screen target whose row 0 is the top of the picture, as in Direct3D.
// So nothing in a texture or render target is ever upside down, and only the final copy to the window flips.
// Seen from OpenGL the picture is mirrored, which is why front faces and cull modes are swapped below.
#include "win32.h"
#include "d3d8.h"
#include <SDL3/SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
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
typedef struct GLRes { GLuint id; uint32_t version; int valid; } GLRes;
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
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
  tw = (int)d3d_dev.pp[0]; th = (int)d3d_dev.pp[1];
  window = SDL_CreateWindow("Max Payne 2", tw, th, SDL_WINDOW_OPENGL);
  if (!window || !SDL_GL_CreateContext(window)) { fprintf(stderr, "gfx: no window or OpenGL context: %s\n", SDL_GetError()); off = 1; return 0; }
  SDL_GL_SetSwapInterval(0);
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
  snprintf(path, sizeof path, "out/shot_%u.png", frame);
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
static void pump_events(void) {
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    switch (e.type) {
      case SDL_EVENT_QUIT: fprintf(stderr, "gfx: window closed\n"); exit(0);
      case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: { const struct KeyMap *k = key_by_sdl(e.key.scancode); if (k && !e.key.repeat) key_event(k, e.type == SDL_EVENT_KEY_DOWN); break; }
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

void gfx_present(void) {
  pointer_x = last_x; pointer_y = last_y; last_x = last_y = -1;
  scripted_input(d3d8_frame);
  if (!init()) return;
  if (want_shot(d3d8_frame)) screenshot(d3d8_frame);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  int ww, wh;
  SDL_GetWindowSizeInPixels(window, &ww, &wh);
  glDisable(GL_SCISSOR_TEST);
  glBlitFramebuffer(0, 0, tw, th, 0, wh, ww, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR); // flipped: row 0 goes to the top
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
void gfx_resource_freed(int i) {
  if (off || i >= glres_n || !glres[i].valid) return;
  if (d3d_res[i].kind == K_TEXTURE || d3d_res[i].kind == K_CUBE) glDeleteTextures(1, &glres[i].id);
  else glDeleteBuffers(1, &glres[i].id);
  memset(&glres[i], 0, sizeof *glres);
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
  if (t->kind != K_TEXTURE) { once("texture kind", t->kind); return 0; }
  if (!g->valid) { glGenTextures(1, &g->id); g->valid = 1; g->version = ~t->version; }
  glBindTexture(GL_TEXTURE_2D, g->id);
  if (g->version != t->version) {
    g->version = t->version;
    static uint8_t *buf;
    static size_t cap;
    int last = -1;
    for (uint32_t l = 0; l < t->levels; l++) {
      Res *s = &d3d_res[t->subs[l]];
      if (!s->mem) break; // levels the game never filled are left out
      size_t need = 4 * (size_t)s->w * s->h;
      if (need > cap) { buf = realloc(buf, need); cap = need; }
      GLenum comp = to_rgba(s, buf);
      if (comp) glCompressedTexImage2D(GL_TEXTURE_2D, (GLint)l, comp, (GLsizei)s->w, (GLsizei)s->h, 0, (GLsizei)s->size, MEM + s->mem);
      else glTexImage2D(GL_TEXTURE_2D, (GLint)l, GL_RGBA8, (GLsizei)s->w, (GLsizei)s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
      last = (int)l;
    }
    if (last < 0) { static const uint8_t black[4] = {0, 0, 0, 255}; glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black); last = 0; }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, last);
  }
  return g->id;
}
static GLenum address(uint32_t a) { return a == 1 ? GL_REPEAT : a == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE; }
static void sampler(uint32_t stage, int has_mips) {
  const uint32_t *t = d3d_dev.tss[stage];
  uint32_t mag = t[16], min = t[17], mip = has_mips ? t[18] : 0;
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)address(t[13]));
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)address(t[14]));
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag >= 2 ? GL_LINEAR : GL_NEAREST);
  GLint f = min >= 2 ? (mip >= 2 ? GL_LINEAR_MIPMAP_LINEAR : mip == 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR)
                     : (mip >= 2 ? GL_NEAREST_MIPMAP_LINEAR : mip == 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
}

// ---- fixed-function shaders ----------------------------------------------------------------------------------
// One program per combination of vertex layout and texture stage setup, built when first needed.
typedef struct Key {
  uint8_t rhw, diffuse, specular, ntex, spec_add, alpha_func;
  uint8_t stages;                 // how many texture stages are active
  uint8_t op[8][2], arg[8][6];    // colour op, alpha op; colour args 1 2 0, alpha args 1 2 0
  uint8_t has_tex[8], tci[8], result_temp[8];
} Key;
typedef struct Program { Key key; GLuint id; GLint u_vp, u_wvp, u_tfactor, u_alpharef; } Program;
static Program programs[256];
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
static Program *program_for(const Key *k) {
  for (int i = 0; i < program_n; i++) if (!memcmp(&programs[i].key, k, sizeof *k)) return &programs[i];
  if (program_n == 256) { fprintf(stderr, "gfx: too many shader combinations\n"); exit(2); }
  Program *p = &programs[program_n++];
  p->key = *k;
  // vertex shader
  src_n = 0;
  emit(GLSL_VERSION "layout(location=0) in vec4 a_pos;\nlayout(location=2) in vec4 a_dif;\nlayout(location=3) in vec4 a_spc;\n");
  for (int i = 0; i < 8; i++) emit("layout(location=%d) in vec4 a_tc%d;\n", 4 + i, i);
  emit("uniform vec4 u_vp;\nuniform mat4 u_wvp;\nout vec4 v_dif;\nout vec4 v_spc;\n");
  for (int i = 0; i < k->stages; i++) emit("out vec4 v_tc%d;\n", i);
  emit("void main() {\n");
  if (k->rhw) // screen coordinates: x, y in pixels of the target, z in 0..1, 1/w for perspective
    emit("  float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;\n"
         "  gl_Position = vec4((a_pos.x + 0.5 - u_vp.x) * u_vp.z - 1.0, (a_pos.y + 0.5 - u_vp.y) * u_vp.w - 1.0, a_pos.z * 2.0 - 1.0, 1.0) * w;\n");
  else // clip space: flip y (row 0 is the top), move by half a pixel, and take z from 0..w to -w..w
    emit("  vec4 p = u_wvp * vec4(a_pos.xyz, 1.0);\n"
         "  gl_Position = vec4(p.x + u_vp.z * 0.5 * p.w, -p.y + u_vp.w * 0.5 * p.w, p.z * 2.0 - p.w, p.w);\n");
  emit("  v_dif = %s;\n  v_spc = %s;\n", k->diffuse ? "a_dif.bgra" : "vec4(1.0)", k->specular ? "a_spc.bgra" : "vec4(0.0)");
  for (int i = 0; i < k->stages; i++) emit("  v_tc%d = a_tc%d;\n", i, k->tci[i] < 8 ? k->tci[i] : 0);
  emit("}\n");
  GLuint vs = compile(GL_VERTEX_SHADER, src);
  // fragment shader
  src_n = 0;
  emit(GLSL_VERSION "in vec4 v_dif;\nin vec4 v_spc;\nuniform vec4 u_tfactor;\nuniform float u_alpharef;\nout vec4 o_colour;\n");
  for (int i = 0; i < k->stages; i++) emit("in vec4 v_tc%d;\nuniform sampler2D u_tex%d;\n", i, i);
  emit("void main() {\n  vec4 cur = v_dif;\n  vec4 tmp = vec4(0.0);\n");
  for (int s = 0; s < k->stages; s++) {
    if (k->has_tex[s]) emit("  vec4 tex%d = texture(u_tex%d, v_tc%d.xy);\n", s, s, s);
    else emit("  vec4 tex%d = vec4(1.0);\n", s); // a stage without a texture reads as white
    const char *dst = k->result_temp[s] ? "tmp" : "cur";
    emit("  {\n  vec4 r = %s;\n", dst);
    emit_op("r", "rgb", k->op[s][0], k, s, 0);
    if (k->op[s][1] != 1) emit_op("r", "a", k->op[s][1], k, s, 1);
    emit("  %s = r;\n  }\n", dst);
  }
  if (k->spec_add) emit("  cur.rgb += v_spc.rgb;\n");
  static const char *const cmp[9] = {0, "true", ">=", "!=", ">", "<=", "==", "<", 0}; // discard when the test fails
  if (k->alpha_func == 1) emit("  discard;\n");
  else if (k->alpha_func >= 2 && k->alpha_func <= 7) emit("  if (cur.a %s u_alpharef) discard;\n", cmp[k->alpha_func]);
  emit("  o_colour = cur;\n}\n");
  GLuint fs = compile(GL_FRAGMENT_SHADER, src);
  p->id = glCreateProgram();
  glAttachShader(p->id, vs);
  glAttachShader(p->id, fs);
  glLinkProgram(p->id);
  GLint ok;
  glGetProgramiv(p->id, GL_LINK_STATUS, &ok);
  if (!ok) { char log[2000]; glGetProgramInfoLog(p->id, sizeof log, 0, log); fprintf(stderr, "gfx: program failed to link: %s\n", log); exit(2); }
  glUseProgram(p->id);
  for (int i = 0; i < k->stages; i++) { char n[16]; snprintf(n, sizeof n, "u_tex%d", i); glUniform1i(glGetUniformLocation(p->id, n), i); }
  p->u_vp = glGetUniformLocation(p->id, "u_vp");
  p->u_wvp = glGetUniformLocation(p->id, "u_wvp");
  p->u_tfactor = glGetUniformLocation(p->id, "u_tfactor");
  p->u_alpharef = glGetUniformLocation(p->id, "u_alpharef");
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
static void viewport(uint32_t vp[6]) {
  memcpy(vp, d3d_dev.viewport, 24);
  if (!vp[2] || !vp[3]) { vp[0] = vp[1] = 0; vp[2] = (uint32_t)tw; vp[3] = (uint32_t)th; }
}
static void apply_state(void) {
  const uint32_t *r = d3d_dev.rs;
  uint32_t vp[6];
  float minz, maxz;
  viewport(vp);
  memcpy(&minz, &vp[4], 4); memcpy(&maxz, &vp[5], 4);
  if (d3d_st.rt != d3d_st.backbuffer) once("render target other than the back buffer", (uint32_t)d3d_st.rt);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glViewport((GLint)vp[0], (GLint)vp[1], (GLsizei)vp[2], (GLsizei)vp[3]);
#ifdef __EMSCRIPTEN__
  glDepthRangef(minz, maxz);
#else
  glDepthRange(minz, maxz);
#endif
  if (r[7] && d3d_st.ds >= 0) { glEnable(GL_DEPTH_TEST); glDepthFunc(GL_NEVER + (r[23] ? r[23] - 1 : 7)); glDepthMask(r[14] != 0); }
  else glDisable(GL_DEPTH_TEST); // also means no depth writes, as in Direct3D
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
  if (r[52]) once("stencil test", r[52]);
  if (r[28]) once("fog", r[28]);
}

void gfx_clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t colour, float z, uint32_t stencil) {
  if (!init()) return;
  uint32_t vp[6];
  viewport(vp);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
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
  GLbitfield mask = (flags & 1 ? GL_COLOR_BUFFER_BIT : 0) | (flags & 2 ? GL_DEPTH_BUFFER_BIT : 0) | (flags & 4 ? GL_STENCIL_BUFFER_BIT : 0);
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
  float r[16];
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++) { float s = 0; for (int k = 0; k < 4; k++) s += a[4 * i + k] * b[4 * k + j]; r[4 * i + j] = s; }
  memcpy(o, r, 64);
}
static GLuint buffer_for(int i, GLenum target) {
  Res *b = &d3d_res[i];
  GLRes *g = glres_at(i);
  if (!g->valid) { glGenBuffers(1, &g->id); g->valid = 1; g->version = ~b->version; }
  glBindBuffer(target, g->id);
  if (g->version != b->version) {
    g->version = b->version;
    if (b->mem) glBufferData(target, (GLsizeiptr)b->size, MEM + b->mem, GL_DYNAMIC_DRAW);
    else glBufferData(target, (GLsizeiptr)b->size, 0, GL_DYNAMIC_DRAW);
  }
  return g->id;
}

void gfx_draw(const DrawCall *d) {
  if (!init()) return;
  uint32_t fvf = d3d_st.vshader;
  if (fvf & 1) { once("vertex shader program", fvf); return; }
  if (d3d_st.pshader) { once("pixel shader program", d3d_st.pshader); return; }
  uint32_t pos = fvf & 0xE;
  if (pos != 2 && pos != 4) { once("vertex blending format", fvf); return; }
  const uint32_t *r = d3d_dev.rs;
  if (pos == 2 && r[137] && (fvf & 0x10)) once("lighting", 1);

  // what the shader must do
  Key k;
  memset(&k, 0, sizeof k);
  k.rhw = pos == 4;
  k.diffuse = (fvf & 0x40) != 0;
  k.specular = (fvf & 0x80) != 0;
  k.ntex = (uint8_t)((fvf >> 8) & 15);
  k.spec_add = r[29] != 0;
  k.alpha_func = r[15] ? (uint8_t)r[25] : 8;
  for (int s = 0; s < 8; s++) {
    const uint32_t *t = d3d_dev.tss[s];
    if (t[1] <= 1) break; // COLOROP disable ends the cascade
    k.stages = (uint8_t)(s + 1);
    k.op[s][0] = (uint8_t)t[1]; k.op[s][1] = (uint8_t)t[4];
    k.arg[s][0] = (uint8_t)t[2]; k.arg[s][1] = (uint8_t)t[3]; k.arg[s][2] = (uint8_t)t[26];
    k.arg[s][3] = (uint8_t)t[5]; k.arg[s][4] = (uint8_t)t[6]; k.arg[s][5] = (uint8_t)t[27];
    k.has_tex[s] = d3d_st.tex[s] >= 0;
    k.tci[s] = (uint8_t)(t[11] & 0xFFFF);
    if (t[11] >> 16) once("generated texture coordinates", t[11]);
    if (t[24] & 0xFF) once("texture coordinate transform", t[24]);
    k.result_temp[s] = t[28] == 5;
  }
  Program *p = program_for(&k);
  apply_state();
  glUseProgram(p->id);
  uint32_t vp[6];
  viewport(vp);
  if (k.rhw) glUniform4f(p->u_vp, (float)vp[0], (float)vp[1], 2.0f / (float)vp[2], 2.0f / (float)vp[3]);
  else {
    float wv[16], wvp[16];
    matmul(wv, d3d_dev.xf[256], d3d_dev.xf[2]); // world * view
    matmul(wvp, wv, d3d_dev.xf[3]);             // * projection
    glUniform4f(p->u_vp, 0, 0, 2.0f / (float)vp[2], 2.0f / (float)vp[3]);
    glUniformMatrix4fv(p->u_wvp, 1, GL_FALSE, wvp); // Direct3D rows become GL columns, so "matrix * vector" in the shader is "vector * matrix" in Direct3D
  }
  uint32_t tf = r[60];
  glUniform4f(p->u_tfactor, ((tf >> 16) & 255) / 255.0f, ((tf >> 8) & 255) / 255.0f, (tf & 255) / 255.0f, (tf >> 24) / 255.0f);
  glUniform1f(p->u_alpharef, (r[24] & 255) / 255.0f);
  for (int s = 0; s < k.stages; s++) {
    if (!k.has_tex[s]) continue;
    glActiveTexture(GL_TEXTURE0 + (GLenum)s);
    if (texture_for(d3d_st.tex[s])) sampler((uint32_t)s, d3d_res[d3d_st.tex[s]].levels > 1 && d3d_res[d3d_res[d3d_st.tex[s]].subs[1]].mem);
  }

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
  uint32_t stride, base = 0; // base: byte offset of vertex 0 in the bound buffer
  int indexed = d->kind == DRAW_INDEXED || d->kind == DRAW_INDEXED_UP;
  if (d->kind == DRAW_UP || d->kind == DRAW_INDEXED_UP) {
    stride = d->stride;
    uint32_t count = indexed ? d->min_index + d->nverts : nv;
    glBindBuffer(GL_ARRAY_BUFFER, stream_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(count * stride), MEM + d->data, GL_STREAM_DRAW);
  } else {
    if (d3d_st.vb[0] < 0) return;
    stride = d3d_st.stride[0];
    buffer_for(d3d_st.vb[0], GL_ARRAY_BUFFER);
    if (indexed) base = d3d_st.base_index * stride;
  }
  { // where this lands on screen (top-left corner), so a scripted click can follow the game's pointer
    uint32_t va = 0, n = nv;
    if (d->kind == DRAW_UP || d->kind == DRAW_INDEXED_UP) va = d->data + (indexed ? d->min_index * stride : 0);
    else if (d3d_res[d3d_st.vb[0]].mem) va = d3d_res[d3d_st.vb[0]].mem + base + (indexed ? d->min_index : d->first) * stride;
    if (indexed) n = d->nverts;
    float mnx = 1e9f, mny = 1e9f;
    for (uint32_t i = 0; va && i < n && i < 16; i++) {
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
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, pos == 4 ? 4 : 3, GL_FLOAT, GL_FALSE, (GLsizei)stride, (void *)(uintptr_t)o);
  o += pos == 4 ? 16 : 12;
  if (fvf & 0x10) o += 12; // normal
  if (fvf & 0x20) o += 4;  // point size
  for (int a = 2; a <= 3; a++) {
    if (fvf & (a == 2 ? 0x40 : 0x80)) {
      glEnableVertexAttribArray((GLuint)a);
      glVertexAttribPointer((GLuint)a, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)stride, (void *)(uintptr_t)o);
      o += 4;
    } else glDisableVertexAttribArray((GLuint)a);
  }
  for (uint32_t t = 0; t < 8; t++) {
    if (t < k.ntex) {
      static const int sizes[4] = {2, 3, 4, 1};
      int n = sizes[(fvf >> (16 + 2 * t)) & 3];
      glEnableVertexAttribArray(4 + t);
      glVertexAttribPointer(4 + t, n, GL_FLOAT, GL_FALSE, (GLsizei)stride, (void *)(uintptr_t)o);
      o += 4 * (uint32_t)n;
    } else glDisableVertexAttribArray(4 + t);
  }
  if (!indexed) { glDrawArrays(mode, d->kind == DRAW_UP ? 0 : (GLint)d->first, (GLsizei)nv); return; }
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
}
