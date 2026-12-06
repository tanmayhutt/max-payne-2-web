// Windows, window classes and messages as the game sees them. There is no real window yet: the layer keeps the
// state Windows would keep and delivers messages into the game's own window procedures.
#include "win32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HWND0 0x00050000u
#define MAXWIN 256
#define MAXCLS 128
#define ATOM0 0xC100u
enum { WM_CREATE = 1, WM_DESTROY = 2, WM_MOVE = 3, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7, WM_KILLFOCUS = 8, WM_SETTEXT = 0xC,
       WM_GETTEXT = 0xD, WM_GETTEXTLENGTH = 0xE, WM_CLOSE = 0x10, WM_QUIT = 0x12, WM_ERASEBKGND = 0x14, WM_SHOWWINDOW = 0x18,
       WM_ACTIVATEAPP = 0x1C, WM_NCCREATE = 0x81, WM_NCDESTROY = 0x82, WM_NCACTIVATE = 0x86 };

typedef struct Class { char name[80]; uint32_t style, wndproc, cls_extra, wnd_extra, hinst, icon, cursor, brush, menu, used; } Class;
typedef struct Prop { char name[48]; uint32_t value; } Prop;
typedef struct Win {
  int alive, shown;
  uint32_t cls, wndproc, style, exstyle, parent, id, userdata, hinst, menu;
  int32_t x, y, w, h;
  char text[256];
  uint32_t extra[16];
  Prop props[8];
} Win;
typedef struct Msg { uint32_t hwnd, msg, wp, lp; } Msg;

static Class classes[MAXCLS];
static Win wins[MAXWIN];
static Msg queue[1024];
static unsigned q_head, q_tail;
static uint32_t hooks[16];
static uint32_t focus_wnd, active_wnd, capture_wnd;
static uint32_t def_proc; // guest address of DefWindowProcA

static Win *win_of(uint32_t h) {
  uint32_t i = (h - HWND0) / 4;
  return (h >= HWND0 && i < MAXWIN && wins[i].alive) ? &wins[i] : 0;
}
static uint32_t hwnd_of(Win *w) { return HWND0 + 4 * (uint32_t)(w - wins); }

// A class is named by a string or by an atom (a small integer).
static Class *class_find(uint32_t name) {
  if (name < 0x10000) return (name >= ATOM0 && name - ATOM0 < MAXCLS && classes[name - ATOM0].used) ? &classes[name - ATOM0] : 0;
  for (int i = 0; i < MAXCLS; i++)
    if (classes[i].used && !strcasecmp(classes[i].name, P(name))) return &classes[i];
  return 0;
}
static uint32_t class_add(const char *name, uint32_t style, uint32_t proc, uint32_t cls_extra, uint32_t wnd_extra, uint32_t hinst,
                          uint32_t icon, uint32_t cursor, uint32_t brush, uint32_t menu) {
  for (int i = 0; i < MAXCLS; i++)
    if (!classes[i].used) {
      Class *k = &classes[i];
      snprintf(k->name, sizeof k->name, "%s", name);
      k->style = style; k->wndproc = proc; k->cls_extra = cls_extra; k->wnd_extra = wnd_extra; k->hinst = hinst;
      k->icon = icon; k->cursor = cursor; k->brush = brush; k->menu = menu; k->used = 1;
      return ATOM0 + (uint32_t)i;
    }
  return 0;
}
static uint32_t class_name_guest(Class *k) { // class names live in guest memory once, for GetClassInfo and CREATESTRUCT
  static uint32_t names[MAXCLS];
  int i = (int)(k - classes);
  if (!names[i]) names[i] = g_strdup(k->name);
  return names[i];
}

static uint32_t send(Cpu *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
  Win *w = win_of(hwnd);
  if (!w || !w->wndproc) return 0;
  uint32_t args[4] = {hwnd, msg, wp, lp};
  return rt_guest_call(c, w->wndproc, 4, args);
}
static void post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
  unsigned next = (q_tail + 1) % 1024;
  if (next == q_head) return;
  queue[q_tail] = (Msg){hwnd, msg, wp, lp};
  q_tail = next;
}

// ---- input from the host, as Windows messages and key state ---------------------------------------------
static uint8_t vk_down[256], vk_char[256]; // keys held; the character each key typed when it went down
static int cursor_x = 512, cursor_y = 384;
static uint32_t input_target(void) { return capture_wnd ? capture_wnd : focus_wnd ? focus_wnd : active_wnd; }
void window_key(uint32_t vk, uint32_t scan, int down, uint32_t ch) { // ch: the character it types, or 0
  if (vk > 255) return;
  int repeat = down && vk_down[vk];
  vk_down[vk] = (uint8_t)down;
  uint32_t lp = 1 | (scan << 16) | (repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30);
  if (down) vk_char[vk] = (uint8_t)ch;
  post(input_target(), down ? 0x100 : 0x101, vk, lp); // WM_KEYDOWN, WM_KEYUP; TranslateMessage makes the WM_CHAR
}
static uint32_t mouse_keys(void) { return (vk_down[1] ? 1u : 0) | (vk_down[2] ? 2u : 0) | (vk_down[4] ? 0x10u : 0); }
void window_mouse_move(int x, int y, int relative) {
  if (relative) { x += cursor_x; y += cursor_y; }
  cursor_x = x < 0 ? 0 : x; cursor_y = y < 0 ? 0 : y;
  post(input_target(), 0x200, mouse_keys(), ((uint32_t)cursor_y << 16) | (uint32_t)cursor_x); // WM_MOUSEMOVE
}
void window_mouse_button(int button, int down) { // 0 left, 1 right, 2 middle
  static const uint32_t vk[3] = {1, 2, 4}, msg[3] = {0x201, 0x204, 0x207};
  if (button < 0 || button > 2) return;
  vk_down[vk[button]] = (uint8_t)down;
  post(input_target(), msg[button] + (down ? 0 : 1), mouse_keys(), ((uint32_t)cursor_y << 16) | (uint32_t)cursor_x);
}
// GetKeyboardState: 0x80 for each key held.
static void u_GetKeyboardState(Cpu *c) { // (256 bytes)
  for (int i = 0; i < 256; i++) w8(ARG(0) + (uint32_t)i, vk_down[i] ? 0x80 : 0);
  RET(1, 1);
}
// ToAscii: the character a key types, upper case with shift held. 1 if it types one, 0 if not.
static void u_ToAscii(Cpu *c) { // (vk, scan code, key state, WORD *out, flags)
  uint32_t vk = ARG(0), st = ARG(2);
  if (vk > 255 || (ARG(1) & 0x8000) || !vk_char[vk]) RET(5, 0);
  int shift = st && ((r8(st + 0x10) | r8(st + 0xA0) | r8(st + 0xA1)) & 0x80);
  uint32_t ch = vk_char[vk];
  if (shift && ch >= 'a' && ch <= 'z') ch -= 32;
  w16(ARG(3), (uint16_t)ch);
  RET(5, 1);
}
// Key names, as Windows gives them for a US keyboard. Index: scan code, 0x80 added for extended keys.
static const char *key_name(unsigned code) {
  static const char *const named[][2] = {
    {"\x01", "Esc"}, {"\x0c", "-"}, {"\x0d", "="}, {"\x0e", "Backspace"}, {"\x0f", "Tab"}, {"\x1a", "["}, {"\x1b", "]"},
    {"\x1c", "Enter"}, {"\x1d", "Ctrl"}, {"\x27", ";"}, {"\x28", "'"}, {"\x29", "`"}, {"\x2a", "Shift"}, {"\x2b", "\\"},
    {"\x33", ","}, {"\x34", "."}, {"\x35", "/"}, {"\x36", "Right Shift"}, {"\x37", "Num *"}, {"\x38", "Alt"}, {"\x39", "Space"},
    {"\x3a", "Caps Lock"}, {"\x45", "Pause"}, {"\x46", "Scroll Lock"}, {"\x47", "Num 7"}, {"\x48", "Num 8"}, {"\x49", "Num 9"},
    {"\x4a", "Num -"}, {"\x4b", "Num 4"}, {"\x4c", "Num 5"}, {"\x4d", "Num 6"}, {"\x4e", "Num +"}, {"\x4f", "Num 1"},
    {"\x50", "Num 2"}, {"\x51", "Num 3"}, {"\x52", "Num 0"}, {"\x53", "Num Del"}, {"\x56", "\\"}, {"\x57", "F11"}, {"\x58", "F12"},
    {"\x9c", "Num Enter"}, {"\x9d", "Right Ctrl"}, {"\xb5", "Num /"}, {"\xb7", "Prnt Scrn"}, {"\xb8", "Right Alt"},
    {"\xc5", "Num Lock"}, {"\xc7", "Home"}, {"\xc8", "Up"}, {"\xc9", "Page Up"}, {"\xcb", "Left"}, {"\xcd", "Right"},
    {"\xcf", "End"}, {"\xd0", "Down"}, {"\xd1", "Page Down"}, {"\xd2", "Insert"}, {"\xd3", "Delete"},
    {"\xdb", "Left Windows"}, {"\xdc", "Right Windows"}, {"\xdd", "Application"}};
  static const char *const rows[] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"};
  static const unsigned first[] = {0x02, 0x10, 0x1E, 0x2C};
  static char one[2];
  for (unsigned i = 0; i < sizeof named / sizeof *named; i++) if ((unsigned char)named[i][0][0] == code) return named[i][1];
  for (int r = 0; r < 4; r++)
    if (code >= first[r] && code < first[r] + strlen(rows[r])) { one[0] = rows[r][code - first[r]]; one[1] = 0; return one; }
  if (code >= 0x3B && code <= 0x44) { static char f[4]; snprintf(f, sizeof f, "F%u", code - 0x3A); return f; }
  return 0;
}
static void u_GetKeyNameTextA(Cpu *c) { // (lParam, buffer, size): bits 16-23 scan code, 24 extended, 25 left and right alike
  uint32_t lp = ARG(0), size = ARG(2);
  unsigned code = ((lp >> 16) & 0x7F) | (lp & (1u << 24) ? 0x80 : 0);
  if (lp & (1u << 25)) { if (code == 0x36) code = 0x2A; if (code == 0x9D) code = 0x1D; if (code == 0xB8) code = 0x38; }
  const char *n = key_name(code);
  if (!n || !size) { if (size) w8(ARG(1), 0); RET(3, 0); }
  uint32_t len = (uint32_t)strlen(n);
  if (len > size - 1) len = size - 1;
  memcpy(P(ARG(1)), n, len);
  w8(ARG(1) + len, 0);
  RET(3, len);
}
static void u_MapVirtualKeyA(Cpu *c) { // (code, type): 0 key to scan code, 1 and 3 scan code to key, 2 key to character
  uint32_t code = ARG(0), type = ARG(1), r = 0;
  if (type == 0) r = key_scan_of_vk(code) & 0x7F;
  else if (type == 1 || type == 3) r = key_vk_of_scan(code & 0x7F);
  else if (type == 2) { r = key_char_of_vk(code); if (r >= 'a' && r <= 'z') r -= 32; }
  RET(2, r);
}
static void u_VkKeyScanA(Cpu *c) { // (character): key in the low byte, 1 in the high byte when shift is needed
  uint32_t ch = ARG(0) & 0xFF, shift = 0;
  if (ch >= 'A' && ch <= 'Z') { ch += 32; shift = 0x100; }
  for (uint32_t vk = 1; vk < 256; vk++) if (key_char_of_vk(vk) == ch) RET(1, vk | shift);
  RET(1, 0xFFFF);
}
// TranslateMessage: a key that types a character gets a WM_CHAR after its WM_KEYDOWN, as on Windows.
static void u_TranslateMessage(Cpu *c) { // (msg)
  uint32_t m = ARG(0), msg = r32(m + 4), vk = r32(m + 8);
  if ((msg == 0x100 || msg == 0x104) && vk < 256 && vk_char[vk]) { post(r32(m), msg == 0x100 ? 0x102 : 0x106, vk_char[vk], r32(m + 12)); RET(1, 1); }
  RET(1, 0);
}
// TranslateAcceleratorA: a key in the game's accelerator table becomes the WM_COMMAND the table names, sent at once.
// Table entries (the resource layout): flags, key, command, padding; flags 1 virtual key, 4 shift, 8 ctrl, 0x10 alt,
// 0x80 last entry.
static void u_TranslateAcceleratorA(Cpu *c) { // (hwnd, table, msg)
  uint32_t t = ARG(1), m = ARG(2);
  if (!t || !m) RET(3, 0);
  uint32_t msg = r32(m + 4), key = r32(m + 8);
  int keydown = msg == 0x100 || msg == 0x104, chr = msg == 0x102 || msg == 0x106;
  if (!keydown && !chr) RET(3, 0);
  int shift = vk_down[0x10] || vk_down[0xA0] || vk_down[0xA1], ctrl = vk_down[0x11] || vk_down[0xA2] || vk_down[0xA3];
  int alt = vk_down[0x12] || vk_down[0xA4] || vk_down[0xA5] || msg == 0x104 || msg == 0x106;
  for (int i = 0; i < 512; i++) {
    uint32_t e = t + 8 * (uint32_t)i, f = r16(e), k = r16(e + 2), cmd = r16(e + 4);
    int match;
    if (f & 1) match = keydown && k == key && !!(f & 4) == shift && !!(f & 8) == ctrl && !!(f & 0x10) == alt;
    else match = chr && k == key && !!(f & 0x10) == alt;
    if (match) { send(c, ARG(0), 0x111, cmd | (1u << 16), 0); RET(3, 1); } // WM_COMMAND, from an accelerator
    if (f & 0x80) break;
  }
  RET(3, 0);
}
static void u_GetKeyState(Cpu *c) { RET(1, ARG(0) < 256 && vk_down[ARG(0)] ? 0xFFFF8000u : 0); }
static void u_GetAsyncKeyState(Cpu *c) { RET(1, ARG(0) < 256 && vk_down[ARG(0)] ? 0xFFFF8000u : 0); }
static void u_GetCursorPos(Cpu *c) { w32(ARG(0), (uint32_t)cursor_x); w32(ARG(0) + 4, (uint32_t)cursor_y); RET(1, 1); }
static void u_SetCursorPos(Cpu *c) { cursor_x = (int)ARG(0); cursor_y = (int)ARG(1); RET(2, 1); }

// ---- classes ------------------------------------------------------------------------------------------
static void u_RegisterClassA(Cpu *c) { // WNDCLASSA: style, proc, clsExtra, wndExtra, hInstance, icon, cursor, brush, menu name, class name
  uint32_t o = ARG(0), name = r32(o + 36);
  if (class_find(name)) { last_error = 1410; RET(1, 0); }
  char tmp[16];
  if (name < 0x10000) snprintf(tmp, sizeof tmp, "#%u", name);
  uint32_t atom = class_add(name < 0x10000 ? tmp : P(name), r32(o), r32(o + 4), r32(o + 8), r32(o + 12), r32(o + 16), r32(o + 20), r32(o + 24), r32(o + 28), r32(o + 32));
  if (rt_trace) fprintf(stderr, "  class \"%s\" proc=%08x -> %x\n", name < 0x10000 ? tmp : P(name), r32(o + 4), atom);
  RET(1, atom);
}
static void u_RegisterClassExA(Cpu *c) { // WNDCLASSEXA: size, then WNDCLASSA fields, then small icon
  uint32_t o = ARG(0) + 4, name = r32(o + 36);
  if (class_find(name)) { last_error = 1410; RET(1, 0); }
  RET(1, class_add(P(name), r32(o), r32(o + 4), r32(o + 8), r32(o + 12), r32(o + 16), r32(o + 20), r32(o + 24), r32(o + 28), r32(o + 32)));
}
static void fill_class(Class *k, uint32_t o) {
  w32(o, k->style); w32(o + 4, k->wndproc); w32(o + 8, k->cls_extra); w32(o + 12, k->wnd_extra); w32(o + 16, k->hinst);
  w32(o + 20, k->icon); w32(o + 24, k->cursor); w32(o + 28, k->brush); w32(o + 32, k->menu); w32(o + 36, class_name_guest(k));
}
static void u_GetClassInfoA(Cpu *c) { // (instance, class name, WNDCLASSA*)
  Class *k = class_find(ARG(1));
  if (!k) { last_error = 1411; RET(3, 0); }
  fill_class(k, ARG(2));
  RET(3, 1);
}
static void u_GetClassInfoExA(Cpu *c) {
  Class *k = class_find(ARG(1));
  if (!k) { last_error = 1411; RET(3, 0); }
  fill_class(k, ARG(2) + 4);
  w32(ARG(2) + 44, 0);
  RET(3, 1);
}
static void u_UnregisterClassA(Cpu *c) { Class *k = class_find(ARG(0)); if (k) k->used = 0; RET(2, k != 0); }
static void u_GetClassNameA(Cpu *c) { // (hwnd, buffer, size)
  Win *w = win_of(ARG(0));
  if (!w || !ARG(2)) RET(3, 0);
  snprintf(P(ARG(1)), ARG(2), "%s", classes[w->cls].name);
  RET(3, strlen(P(ARG(1))));
}
static void u_GetClassLongA(Cpu *c) { // (hwnd, index)
  Win *w = win_of(ARG(0));
  if (!w) RET(2, 0);
  Class *k = &classes[w->cls];
  switch ((int32_t)ARG(1)) {
    case -24: RET(2, k->wndproc);
    case -26: RET(2, k->style);
    case -10: RET(2, k->brush);
    case -12: RET(2, k->cursor);
    case -14: RET(2, k->icon);
    case -16: RET(2, k->hinst);
    case -32: RET(2, ATOM0 + w->cls);
    default: RET(2, 0);
  }
}

// ---- windows ------------------------------------------------------------------------------------------
static void destroy(Cpu *c, uint32_t hwnd) {
  Win *w = win_of(hwnd);
  if (!w) return;
  for (int i = 0; i < MAXWIN; i++)
    if (wins[i].alive && wins[i].parent == hwnd) destroy(c, HWND0 + 4 * (uint32_t)i);
  send(c, hwnd, WM_DESTROY, 0, 0);
  send(c, hwnd, WM_NCDESTROY, 0, 0);
  w->alive = 0;
  if (focus_wnd == hwnd) focus_wnd = 0;
  if (active_wnd == hwnd) active_wnd = 0;
  if (capture_wnd == hwnd) capture_wnd = 0;
}

static void u_CreateWindowExA(Cpu *c) { // (exstyle, class, name, style, x, y, w, h, parent, menu, instance, param)
  Class *k = class_find(ARG(1));
  if (!k) { fprintf(stderr, "  CreateWindowExA: unknown class %s\n", ARG(1) < 0x10000 ? "(atom)" : P(ARG(1))); last_error = 1407; RET(12, 0); }
  Win *w = 0;
  for (int i = 1; i < MAXWIN; i++) if (!wins[i].alive) { w = &wins[i]; break; }
  if (!w) RET(12, 0);
  memset(w, 0, sizeof *w);
  w->alive = 1;
  w->cls = (uint32_t)(k - classes);
  w->wndproc = k->wndproc;
  w->exstyle = ARG(0); w->style = ARG(3); w->parent = ARG(8); w->hinst = ARG(10);
  w->x = (int32_t)ARG(4); w->y = (int32_t)ARG(5); w->w = (int32_t)ARG(6); w->h = (int32_t)ARG(7);
  if ((uint32_t)w->x == 0x80000000u) w->x = w->y = 0;
  if ((uint32_t)w->w == 0x80000000u) { w->w = 1024; w->h = 768; }
  if (w->style & 0x40000000u) w->id = ARG(9); else w->menu = ARG(9); // child windows carry an id in the menu argument
  if (ARG(2)) snprintf(w->text, sizeof w->text, "%s", P(ARG(2)));
  uint32_t hwnd = hwnd_of(w);
  if (rt_trace) fprintf(stderr, "  window %x class \"%s\" \"%s\" style=%08x %dx%d\n", hwnd, k->name, w->text, w->style, w->w, w->h);
  // CREATESTRUCTA followed by CBT_CREATEWND {lpcs, hwndInsertAfter}
  uint32_t cs = g_alloc(48 + 8, 1);
  w32(cs, ARG(11)); w32(cs + 4, ARG(10)); w32(cs + 8, ARG(9)); w32(cs + 12, ARG(8)); w32(cs + 16, (uint32_t)w->h); w32(cs + 20, (uint32_t)w->w);
  w32(cs + 24, (uint32_t)w->y); w32(cs + 28, (uint32_t)w->x); w32(cs + 32, ARG(3)); w32(cs + 36, ARG(2)); w32(cs + 40, class_name_guest(k)); w32(cs + 44, ARG(0));
  w32(cs + 48, cs);
  if (hooks[5]) { // WH_CBT: MFC attaches its window object here, before the first message
    uint32_t args[3] = {3 /* HCBT_CREATEWND */, hwnd, cs + 48};
    if (rt_guest_call(c, hooks[5], 3, args)) { w->alive = 0; g_free(cs); RET(12, 0); }
  }
  if (!send(c, hwnd, WM_NCCREATE, 0, cs)) { w->alive = 0; g_free(cs); RET(12, 0); }
  if (send(c, hwnd, WM_CREATE, 0, cs) == 0xFFFFFFFFu) { destroy(c, hwnd); g_free(cs); RET(12, 0); }
  g_free(cs);
  if (!win_of(hwnd)) RET(12, 0);
  send(c, hwnd, WM_SIZE, 0, ((uint32_t)w->h << 16) | ((uint32_t)w->w & 0xFFFF));
  send(c, hwnd, WM_MOVE, 0, ((uint32_t)w->y << 16) | ((uint32_t)w->x & 0xFFFF));
  if (w->style & 0x10000000u) { w->shown = 1; send(c, hwnd, WM_SHOWWINDOW, 1, 0); }
  RET(12, win_of(hwnd) ? hwnd : 0);
}
static void u_DestroyWindow(Cpu *c) { uint32_t h = ARG(0); int ok = win_of(h) != 0; destroy(c, h); RET(1, ok); }

static void activate(Cpu *c, uint32_t hwnd) {
  if (active_wnd == hwnd) return;
  active_wnd = hwnd;
  send(c, hwnd, WM_ACTIVATEAPP, 1, 0);
  send(c, hwnd, WM_NCACTIVATE, 1, 0);
  send(c, hwnd, WM_ACTIVATE, 1, 0);
  if (focus_wnd != hwnd && win_of(hwnd)) { focus_wnd = hwnd; send(c, hwnd, WM_SETFOCUS, 0, 0); }
}
static void u_ShowWindow(Cpu *c) { // (hwnd, command)
  Win *w = win_of(ARG(0));
  if (!w) RET(2, 0);
  int was = w->shown, show = ARG(1) != 0;
  uint32_t h = ARG(0);
  if (was != show) {
    w->shown = show;
    if (show) w->style |= 0x10000000u; else w->style &= ~0x10000000u;
    send(c, h, WM_SHOWWINDOW, (uint32_t)show, 0);
    if (show && !(w->style & 0x40000000u)) activate(c, h);
  }
  RET(2, was);
}
static void u_DefWindowProcA(Cpu *c) { // (hwnd, message, wParam, lParam)
  Win *w = win_of(ARG(0));
  uint32_t msg = ARG(1), wp = ARG(2), lp = ARG(3), h = ARG(0);
  if (!w) RET(4, 0);
  switch (msg) {
    case WM_NCCREATE: RET(4, 1);
    case WM_ERASEBKGND: RET(4, 1);
    case WM_CLOSE: destroy(c, h); RET(4, 0);
    case WM_SETTEXT: snprintf(w->text, sizeof w->text, "%s", lp ? P(lp) : ""); RET(4, 1);
    case WM_GETTEXTLENGTH: RET(4, strlen(w->text));
    case WM_GETTEXT: if (!wp) RET(4, 0); snprintf(P(lp), wp, "%s", w->text); RET(4, strlen(P(lp)));
    case WM_NCACTIVATE: RET(4, 1);
    default: RET(4, 0);
  }
}
static void u_CallWindowProcA(Cpu *c) { // (proc, hwnd, message, wParam, lParam)
  uint32_t args[4] = {ARG(1), ARG(2), ARG(3), ARG(4)};
  uint32_t r = ARG(0) ? rt_guest_call(c, ARG(0), 4, args) : 0;
  RET(5, r);
}
static void u_SendMessageA(Cpu *c) { uint32_t r = send(c, ARG(0), ARG(1), ARG(2), ARG(3)); RET(4, r); }
static void u_PostMessageA(Cpu *c) { post(ARG(0), ARG(1), ARG(2), ARG(3)); RET(4, 1); }
static void u_PostQuitMessage(Cpu *c) { post(0, WM_QUIT, ARG(0), 0); RET(1, 0); }

// A key message taken from the queue first goes to the game's keyboard hook (WH_KEYBOARD), as on Windows:
// code 0 when the message is removed, 3 when it is only looked at. A hook that returns nonzero swallows it.
static int take(Cpu *c, uint32_t o, int remove) {
  Msg m;
  for (;;) {
    if (q_head == q_tail) return 0;
    m = queue[q_head];
    if (remove) q_head = (q_head + 1) % 1024;
    if (hooks[2] && m.msg >= 0x100 && m.msg <= 0x105 && m.msg != 0x102 && m.msg != 0x103) {
      uint32_t args[3] = {remove ? 0u : 3u, m.wp, m.lp};
      if (rt_guest_call(c, hooks[2], 3, args) && remove) continue;
    }
    break;
  }
  w32(o, m.hwnd); w32(o + 4, m.msg); w32(o + 8, m.wp); w32(o + 12, m.lp); w32(o + 16, 0); w32(o + 20, 0); w32(o + 24, 0);
  return 1;
}
static void u_PeekMessageA(Cpu *c) { RET(5, take(c, ARG(0), ARG(4) & 1)); } // (msg, hwnd, min, max, remove)
static void u_GetMessageA(Cpu *c) { // (msg, hwnd, min, max): 0 on WM_QUIT
  if (!take(c, ARG(0), 1)) rt_trap(c, r32(c->esp), "GetMessageA with an empty queue: the game would wait here for input");
  RET(4, r32(ARG(0) + 4) != WM_QUIT);
}
static void u_DispatchMessageA(Cpu *c) { uint32_t o = ARG(0); uint32_t r = send(c, r32(o), r32(o + 4), r32(o + 8), r32(o + 12)); RET(1, r); }

static void u_GetWindowLongA(Cpu *c) { // (hwnd, index)
  Win *w = win_of(ARG(0));
  int32_t i = (int32_t)ARG(1);
  if (!w) RET(2, 0);
  switch (i) {
    case -4: RET(2, w->wndproc);
    case -6: RET(2, w->hinst);
    case -8: RET(2, w->parent);
    case -12: RET(2, w->id);
    case -16: RET(2, w->style);
    case -20: RET(2, w->exstyle);
    case -21: RET(2, w->userdata);
  }
  RET(2, (i >= 0 && i < 64) ? w->extra[i / 4] : 0);
}
static void u_SetWindowLongA(Cpu *c) { // (hwnd, index, value) -> previous value
  Win *w = win_of(ARG(0));
  int32_t i = (int32_t)ARG(1);
  uint32_t v = ARG(2), old = 0;
  if (!w) RET(3, 0);
  switch (i) {
    case -4: old = w->wndproc; w->wndproc = v; break;
    case -6: old = w->hinst; w->hinst = v; break;
    case -8: old = w->parent; w->parent = v; break;
    case -12: old = w->id; w->id = v; break;
    case -16: old = w->style; w->style = v; break;
    case -20: old = w->exstyle; w->exstyle = v; break;
    case -21: old = w->userdata; w->userdata = v; break;
    default: if (i >= 0 && i < 64) { old = w->extra[i / 4]; w->extra[i / 4] = v; }
  }
  RET(3, old);
}
// Properties: named values attached to a window. The name is a string or an atom.
static void prop_name(uint32_t name, char *out, size_t cap) {
  if (name < 0x10000) snprintf(out, cap, "#%u", name); else snprintf(out, cap, "%s", P(name));
}
static Prop *prop_find(Win *w, uint32_t name, int create) {
  char n[48];
  prop_name(name, n, sizeof n);
  for (int i = 0; i < 8; i++) if (w->props[i].name[0] && !strcasecmp(w->props[i].name, n)) return &w->props[i];
  if (create)
    for (int i = 0; i < 8; i++) if (!w->props[i].name[0]) { strcpy(w->props[i].name, n); return &w->props[i]; }
  return 0;
}
static void u_SetPropA(Cpu *c) { Win *w = win_of(ARG(0)); Prop *p = w ? prop_find(w, ARG(1), 1) : 0; if (p) p->value = ARG(2); RET(3, p != 0); }
static void u_GetPropA(Cpu *c) { Win *w = win_of(ARG(0)); Prop *p = w ? prop_find(w, ARG(1), 0) : 0; RET(2, p ? p->value : 0); }
static void u_RemovePropA(Cpu *c) {
  Win *w = win_of(ARG(0));
  Prop *p = w ? prop_find(w, ARG(1), 0) : 0;
  uint32_t v = p ? p->value : 0;
  if (p) p->name[0] = 0;
  RET(2, v);
}

static void put_rect(uint32_t o, int32_t l, int32_t t, int32_t r, int32_t b) { w32(o, (uint32_t)l); w32(o + 4, (uint32_t)t); w32(o + 8, (uint32_t)r); w32(o + 12, (uint32_t)b); }
static void u_GetClientRect(Cpu *c) { Win *w = win_of(ARG(0)); if (!w) RET(2, 0); put_rect(ARG(1), 0, 0, w->w, w->h); RET(2, 1); }
static void u_GetWindowRect(Cpu *c) { Win *w = win_of(ARG(0)); if (!w) RET(2, 0); put_rect(ARG(1), w->x, w->y, w->x + w->w, w->y + w->h); RET(2, 1); }
static void resize(Cpu *c, uint32_t h, int32_t x, int32_t y, int32_t cx, int32_t cy, int move, int size) {
  Win *w = win_of(h);
  if (!w) return;
  int moved = move && (w->x != x || w->y != y), sized = size && (w->w != cx || w->h != cy);
  if (move) { w->x = x; w->y = y; }
  if (size) { w->w = cx; w->h = cy; }
  if (sized) send(c, h, WM_SIZE, 0, ((uint32_t)cy << 16) | ((uint32_t)cx & 0xFFFF));
  if (moved) send(c, h, WM_MOVE, 0, ((uint32_t)y << 16) | ((uint32_t)x & 0xFFFF));
}
static void u_SetWindowPos(Cpu *c) { // (hwnd, after, x, y, cx, cy, flags): SWP_NOSIZE 1, SWP_NOMOVE 2, SWP_SHOWWINDOW 0x40, SWP_HIDEWINDOW 0x80
  uint32_t fl = ARG(6), h = ARG(0);
  resize(c, h, (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), (int32_t)ARG(5), !(fl & 2), !(fl & 1));
  Win *w = win_of(h);
  if (w && (fl & 0x40) && !w->shown) { w->shown = 1; w->style |= 0x10000000u; send(c, h, WM_SHOWWINDOW, 1, 0); if (!(w->style & 0x40000000u)) activate(c, h); }
  if (w && (fl & 0x80) && w->shown) { w->shown = 0; w->style &= ~0x10000000u; send(c, h, WM_SHOWWINDOW, 0, 0); }
  RET(7, win_of(h) != 0);
}
static void u_MoveWindow(Cpu *c) { resize(c, ARG(0), (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), 1, 1); RET(6, 1); }
static void u_AdjustWindowRectEx(Cpu *c) { RET(4, 1); } // no borders or caption: the client area is the whole window
static void u_AdjustWindowRect(Cpu *c) { RET(3, 1); }
static void u_IsWindow(Cpu *c) { RET(1, win_of(ARG(0)) != 0); }
static void u_IsWindowVisible(Cpu *c) { Win *w = win_of(ARG(0)); RET(1, w && w->shown); }
static void u_IsWindowEnabled(Cpu *c) { Win *w = win_of(ARG(0)); RET(1, w && !(w->style & 0x08000000u)); }
static void u_EnableWindow(Cpu *c) {
  Win *w = win_of(ARG(0));
  if (!w) RET(2, 0);
  int was_disabled = (w->style & 0x08000000u) != 0;
  if (ARG(1)) w->style &= ~0x08000000u; else w->style |= 0x08000000u;
  RET(2, was_disabled);
}
static void u_GetParent(Cpu *c) { Win *w = win_of(ARG(0)); RET(1, w ? w->parent : 0); }
static void u_GetDlgCtrlID(Cpu *c) { Win *w = win_of(ARG(0)); RET(1, w ? w->id : 0); }
static void u_GetDlgItem(Cpu *c) {
  for (int i = 0; i < MAXWIN; i++)
    if (wins[i].alive && wins[i].parent == ARG(0) && wins[i].id == ARG(1)) RET(2, HWND0 + 4 * (uint32_t)i);
  RET(2, 0);
}
static void u_SetWindowTextA(Cpu *c) { uint32_t r = send(c, ARG(0), WM_SETTEXT, 0, ARG(1)); RET(2, r); }
static void u_GetWindowTextA(Cpu *c) { uint32_t r = send(c, ARG(0), WM_GETTEXT, ARG(2), ARG(1)); RET(3, r); }
static void u_GetWindowTextLengthA(Cpu *c) { uint32_t r = send(c, ARG(0), WM_GETTEXTLENGTH, 0, 0); RET(1, r); }
static void u_SetFocus(Cpu *c) {
  uint32_t old = focus_wnd, h = ARG(0);
  if (old != h) {
    focus_wnd = h;
    if (old) send(c, old, WM_KILLFOCUS, h, 0);
    if (win_of(h)) send(c, h, WM_SETFOCUS, old, 0);
  }
  RET(1, old);
}
static void u_GetFocus(Cpu *c) { RET(0, focus_wnd); }
static void u_SetActiveWindow(Cpu *c) { uint32_t old = active_wnd; activate(c, ARG(0)); RET(1, old); }
static void u_SetForegroundWindow(Cpu *c) { activate(c, ARG(0)); RET(1, 1); }
static void u_GetActiveWindow(Cpu *c) { RET(0, active_wnd); }
static void u_SetCapture(Cpu *c) { uint32_t old = capture_wnd; capture_wnd = ARG(0); RET(1, old); }
static void u_ReleaseCapture(Cpu *c) { capture_wnd = 0; RET(0, 1); }
static void u_GetCapture(Cpu *c) { RET(0, capture_wnd); }
static void u_GetWindowThreadProcessId(Cpu *c) { if (ARG(1)) w32(ARG(1), 1000); RET(2, 1); }

// ---- hooks ------------------------------------------------------------------------------------------
static void u_SetWindowsHookExA(Cpu *c) { // (kind, proc, module, thread)
  uint32_t id = ARG(0) & 15;
  hooks[id] = ARG(1);
  RET(4, 0x00F00000u + id);
}
static void u_UnhookWindowsHookEx(Cpu *c) { hooks[ARG(0) & 15] = 0; RET(1, 1); }

static void u_MessageBoxA(Cpu *c) { // (owner, text, caption, type): logged, answered with OK
  fprintf(stderr, "[message box] %s: %s\n", ARG(2) ? P(ARG(2)) : "", ARG(1) ? P(ARG(1)) : "");
  RET(4, 1);
}

static const struct { const char *name; HostFn fn; } fns[] = {
  {"user32.dll!RegisterClassA", u_RegisterClassA}, {"user32.dll!RegisterClassExA", u_RegisterClassExA}, {"user32.dll!GetClassInfoA", u_GetClassInfoA},
  {"user32.dll!GetClassInfoExA", u_GetClassInfoExA}, {"user32.dll!UnregisterClassA", u_UnregisterClassA}, {"user32.dll!GetClassNameA", u_GetClassNameA},
  {"user32.dll!GetClassLongA", u_GetClassLongA}, {"user32.dll!CreateWindowExA", u_CreateWindowExA}, {"user32.dll!DestroyWindow", u_DestroyWindow},
  {"user32.dll!ShowWindow", u_ShowWindow}, {"user32.dll!DefWindowProcA", u_DefWindowProcA}, {"user32.dll!CallWindowProcA", u_CallWindowProcA},
  {"user32.dll!TranslateMessage", u_TranslateMessage}, {"user32.dll!GetKeyboardState", u_GetKeyboardState}, {"user32.dll!ToAscii", u_ToAscii}, {"user32.dll!GetKeyNameTextA", u_GetKeyNameTextA}, {"user32.dll!MapVirtualKeyA", u_MapVirtualKeyA}, {"user32.dll!VkKeyScanA", u_VkKeyScanA}, {"user32.dll!TranslateAcceleratorA", u_TranslateAcceleratorA},
  {"user32.dll!GetKeyState", u_GetKeyState}, {"user32.dll!GetAsyncKeyState", u_GetAsyncKeyState}, {"user32.dll!GetCursorPos", u_GetCursorPos},
  {"user32.dll!SetCursorPos", u_SetCursorPos},
  {"user32.dll!SendMessageA", u_SendMessageA}, {"user32.dll!PostMessageA", u_PostMessageA}, {"user32.dll!PostQuitMessage", u_PostQuitMessage},
  {"user32.dll!PeekMessageA", u_PeekMessageA}, {"user32.dll!GetMessageA", u_GetMessageA}, {"user32.dll!DispatchMessageA", u_DispatchMessageA},
  {"user32.dll!GetWindowLongA", u_GetWindowLongA}, {"user32.dll!SetWindowLongA", u_SetWindowLongA}, {"user32.dll!SetPropA", u_SetPropA},
  {"user32.dll!GetPropA", u_GetPropA}, {"user32.dll!RemovePropA", u_RemovePropA}, {"user32.dll!GetClientRect", u_GetClientRect},
  {"user32.dll!GetWindowRect", u_GetWindowRect}, {"user32.dll!SetWindowPos", u_SetWindowPos}, {"user32.dll!MoveWindow", u_MoveWindow},
  {"user32.dll!AdjustWindowRectEx", u_AdjustWindowRectEx}, {"user32.dll!AdjustWindowRect", u_AdjustWindowRect}, {"user32.dll!IsWindow", u_IsWindow},
  {"user32.dll!IsWindowVisible", u_IsWindowVisible}, {"user32.dll!IsWindowEnabled", u_IsWindowEnabled}, {"user32.dll!EnableWindow", u_EnableWindow},
  {"user32.dll!GetParent", u_GetParent}, {"user32.dll!GetDlgCtrlID", u_GetDlgCtrlID}, {"user32.dll!GetDlgItem", u_GetDlgItem},
  {"user32.dll!SetWindowTextA", u_SetWindowTextA}, {"user32.dll!GetWindowTextA", u_GetWindowTextA},
  {"user32.dll!GetWindowTextLengthA", u_GetWindowTextLengthA}, {"user32.dll!SetFocus", u_SetFocus}, {"user32.dll!GetFocus", u_GetFocus},
  {"user32.dll!SetActiveWindow", u_SetActiveWindow}, {"user32.dll!SetForegroundWindow", u_SetForegroundWindow},
  {"user32.dll!GetActiveWindow", u_GetActiveWindow}, {"user32.dll!GetForegroundWindow", u_GetActiveWindow}, {"user32.dll!SetCapture", u_SetCapture},
  {"user32.dll!ReleaseCapture", u_ReleaseCapture}, {"user32.dll!GetCapture", u_GetCapture},
  {"user32.dll!GetWindowThreadProcessId", u_GetWindowThreadProcessId}, {"user32.dll!SetWindowsHookExA", u_SetWindowsHookExA},
  {"user32.dll!UnhookWindowsHookEx", u_UnhookWindowsHookEx}, {"user32.dll!MessageBoxA", u_MessageBoxA},
};

void window_init(void) {
  for (unsigned i = 0; i < sizeof fns / sizeof *fns; i++) rt_host_register(fns[i].name, fns[i].fn);
  def_proc = rt_host_find("user32.dll!DefWindowProcA");
  static const char *const system_classes[] = {"Button", "Edit", "Static", "ListBox", "ComboBox", "ScrollBar", "#32770", "MDIClient"};
  for (unsigned i = 0; i < sizeof system_classes / sizeof *system_classes; i++) class_add(system_classes[i], 0, def_proc, 0, 30, 0, 0, 0, 0, 0);
}
