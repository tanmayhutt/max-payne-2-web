// DirectInput as the game sees it: one keyboard and one mouse. The devices report "nothing pressed" until a
// host input source (browser key and mouse events) fills `input_keys` and the mouse fields.
#include "win32.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define DI_OK 0u
static uint8_t input_keys[256];      // DirectInput scan codes, 0x80 when down
static int32_t input_mouse_dx, input_mouse_dy, input_mouse_dz; // movement since the last read
static uint8_t input_mouse_buttons[8];

// Buffered events, as GetDeviceData hands them out: (offset, value, time, sequence).
typedef struct Event { uint32_t ofs, data, time, seq; } Event;
static Event queue[3][256];
static unsigned qhead[3], qtail[3], seq;
static void push(int dev, uint32_t ofs, uint32_t data) {
  if (qtail[dev] - qhead[dev] == 256) qhead[dev]++; // full: drop the oldest
  Event *e = &queue[dev][qtail[dev]++ & 255];
  struct timespec ts; // the GetTickCount clock: the game compares event times with it
  clock_gettime(CLOCK_MONOTONIC, &ts);
  e->ofs = ofs; e->data = data; e->time = (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000); e->seq = seq++;
}
// The host's input source (window events, later browser events) calls these.
void input_key(uint8_t dik, int down) {
  uint8_t v = down ? 0x80 : 0;
  if (!dik || input_keys[dik] == v) return;
  input_keys[dik] = v;
  push(1, dik, v);
}
void input_mouse_move(int dx, int dy, int dz) {
  input_mouse_dx += dx; input_mouse_dy += dy; input_mouse_dz += dz;
  if (dx) push(2, 0, (uint32_t)dx);
  if (dy) push(2, 4, (uint32_t)dy);
  if (dz) push(2, 8, (uint32_t)dz);
}
void input_mouse_button(int button, int down) {
  uint8_t v = down ? 0x80 : 0;
  if (button < 0 || button > 7 || input_mouse_buttons[button] == v) return;
  input_mouse_buttons[button] = v;
  push(2, 12 + (uint32_t)button, v);
}

enum { DEV_KEYBOARD = 1, DEV_MOUSE = 2 };
static uint32_t vt_device, the_dinput;

static void u_AddRef(Cpu *c) { RET(1, 2); }
static void u_Release(Cpu *c) { RET(1, 1); }

// ---- devices -------------------------------------------------------------------------------------------------
static void dd_QueryInterface(Cpu *c) { w32(ARG(2), ARG(0)); RET(3, DI_OK); } // newer device interfaces extend this one
static void dd_GetCapabilities(Cpu *c) { // DIDEVCAPS
  uint32_t o = ARG(1), kind = r32(ARG(0) + 4);
  w32(o + 4, 1 | 2);                                    // attached, polled data is immediate
  w32(o + 8, kind == DEV_KEYBOARD ? 0x00000403 : 0x00000102); // keyboard (PC enhanced) or mouse (traditional)
  w32(o + 12, kind == DEV_KEYBOARD ? 0 : 3);            // axes
  w32(o + 16, kind == DEV_KEYBOARD ? 256 : 8);          // buttons
  w32(o + 20, 0);
  RET(2, DI_OK);
}
static void dd_GetProperty(Cpu *c) { // (this, property, DIPROPHEADER*): the value follows the 16-byte header
  uint32_t o = ARG(2);
  switch (ARG(1)) {
    case 1: w32(o + 16, 0); break;                        // buffer size
    case 2: w32(o + 16, 1); break;                        // axis mode: relative
    case 3: w32(o + 16, r32(o + 8) == 8 ? 120 : 1); break; // granularity: the wheel moves in steps of 120
    case 4: w32(o + 16, 0); w32(o + 20, 0); break;        // range: none
    default: RET(3, 0x80004001u);                         // E_NOTIMPL
  }
  RET(3, DI_OK);
}
static void dd_SetProperty(Cpu *c) { RET(3, DI_OK); }
static void dd_Acquire(Cpu *c) { RET(1, DI_OK); }
static void dd_Unacquire(Cpu *c) { RET(1, DI_OK); }
static void dd_GetDeviceState(Cpu *c) { // (this, bytes, data)
  uint32_t n = ARG(1), o = ARG(2), kind = r32(ARG(0) + 4);
  memset(P(o), 0, n);
  if (kind == DEV_KEYBOARD) memcpy(P(o), input_keys, n < 256 ? n : 256);
  else if (n >= 16) { // DIMOUSESTATE: x, y, z, then 4 or 8 buttons
    w32(o, (uint32_t)input_mouse_dx); w32(o + 4, (uint32_t)input_mouse_dy); w32(o + 8, (uint32_t)input_mouse_dz);
    memcpy(P(o + 12), input_mouse_buttons, n - 12 < 8 ? n - 12 : 8);
    input_mouse_dx = input_mouse_dy = input_mouse_dz = 0;
  }
  RET(3, DI_OK);
}
static void dd_GetDeviceData(Cpu *c) { // (this, item size, items or null, count in/out, flags: 1 = peek)
  uint32_t dev = r32(ARG(0) + 4), size = ARG(1), out = ARG(2), want = r32(ARG(3)), n = 0;
  unsigned h = qhead[dev];
  while (n < want && h != qtail[dev]) {
    Event *e = &queue[dev][h++ & 255];
    if (out) { w32(out + n * size, e->ofs); w32(out + n * size + 4, e->data); w32(out + n * size + 8, e->time); w32(out + n * size + 12, e->seq); }
    n++;
  }
  if (!(ARG(4) & 1)) qhead[dev] = h;
  { static int on = -1; if (on < 0) on = getenv("MP2_KEYLOG") != 0; // MP2_KEYLOG: what each buffered read hands the game
    if (on && (n || want == 0)) fprintf(stderr, "dinput: GetDeviceData dev %u want %u gave %u out %x flags %x first ofs %x data %x\n", dev, want, n, out, ARG(4), n ? queue[dev][(h - n) & 255].ofs : 0, n ? queue[dev][(h - n) & 255].data : 0); }
  w32(ARG(3), n);
  RET(5, DI_OK);
}
static void dd_SetDataFormat(Cpu *c) { RET(2, DI_OK); }
static void dd_SetEventNotification(Cpu *c) { RET(2, DI_OK); }
static void dd_SetCooperativeLevel(Cpu *c) { RET(3, DI_OK); }
static void dd_Poll(Cpu *c) { RET(1, DI_OK); }

static const char *const device_methods[30] = {"QueryInterface", "AddRef", "Release", "GetCapabilities", "EnumObjects", "GetProperty",
  "SetProperty", "Acquire", "Unacquire", "GetDeviceState", "GetDeviceData", "SetDataFormat", "SetEventNotification", "SetCooperativeLevel",
  "GetObjectInfo", "GetDeviceInfo", "RunControlPanel", "Initialize", "CreateEffect", "EnumEffects", "GetEffectInfo",
  "GetForceFeedbackState", "SendForceFeedbackCommand", "EnumCreatedEffectObjects", "Escape", "Poll", "SendDeviceData",
  "EnumEffectsInFile", "WriteEffectToFile", "BuildActionMap"};

static uint32_t new_device(uint32_t guid) {
  uint32_t first = r32(guid), kind = first == 0x6F1D2B61u ? DEV_KEYBOARD : first == 0x6F1D2B60u ? DEV_MOUSE : 0;
  if (!kind) return 0;
  if (!vt_device) {
    static HostFn m[30];
    m[0] = dd_QueryInterface; m[1] = u_AddRef; m[2] = u_Release; m[3] = dd_GetCapabilities; m[5] = dd_GetProperty; m[6] = dd_SetProperty; m[7] = dd_Acquire;
    m[8] = dd_Unacquire; m[9] = dd_GetDeviceState; m[10] = dd_GetDeviceData; m[11] = dd_SetDataFormat; m[12] = dd_SetEventNotification;
    m[13] = dd_SetCooperativeLevel; m[25] = dd_Poll;
    vt_device = com_vtable("IDirectInputDevice", device_methods, m, 30);
  }
  uint32_t obj = com_new(vt_device, 4);
  w32(obj + 4, kind);
  fprintf(stderr, "DirectInput: %s device created\n", kind == DEV_KEYBOARD ? "keyboard" : "mouse");
  return obj;
}

// ---- IDirectInput --------------------------------------------------------------------------------------------
static void di_QueryInterface(Cpu *c) { w32(ARG(2), ARG(0)); RET(3, DI_OK); }
static void di_CreateDevice(Cpu *c) { // (this, device id, device**, outer)
  uint32_t d = new_device(ARG(1));
  w32(ARG(2), d);
  RET(4, d ? DI_OK : 0x80040154u); // anything but the system keyboard and mouse: no such device
}
static void di_CreateDeviceEx(Cpu *c) { // (this, device id, interface id, device**, outer)
  uint32_t d = new_device(ARG(1));
  w32(ARG(3), d);
  RET(5, d ? DI_OK : 0x80040154u);
}
static void di_EnumDevices(Cpu *c) { // (this, type, callback, context, flags)
  fprintf(stderr, "DirectInput: EnumDevices type=%u: none reported (no game controllers)\n", ARG(1));
  RET(5, DI_OK);
}
static void di_GetDeviceStatus(Cpu *c) { RET(2, DI_OK); }
static void di_Initialize(Cpu *c) { RET(3, DI_OK); }

static void d_DirectInputCreateA(Cpu *c) { // (instance, version, IDirectInput**, outer)
  static const char *const names[10] = {"QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus",
                                        "RunControlPanel", "Initialize", "FindDevice", "CreateDeviceEx"};
  static const HostFn m[10] = {di_QueryInterface, u_AddRef, u_Release, di_CreateDevice, di_EnumDevices, di_GetDeviceStatus, 0, di_Initialize,
                               0, di_CreateDeviceEx};
  if (!the_dinput) the_dinput = com_object("IDirectInput", names, m, 10, 0);
  fprintf(stderr, "DirectInputCreateA(version %x)\n", ARG(1));
  w32(ARG(2), the_dinput);
  RET(4, DI_OK);
}

void dinput_init(void) { rt_host_register("dinput.dll!DirectInputCreateA", d_DirectInputCreateA); }
