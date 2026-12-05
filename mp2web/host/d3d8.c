// Direct3D 8 as the game sees it. For now only the entry point and the object skeleton exist: every method that
// is not written yet stops the run and names itself, which is how the next one to write is found.
#include "win32.h"
#include "d3d8.h"
#include <stdio.h>
#include <stdlib.h>

static void com_unimplemented(Cpu *c) {
  char msg[200];
  snprintf(msg, sizeof msg, "COM method not implemented: %s", rt_host_name(rt_host_id));
  rt_trap(c, r32(c->esp), msg);
}

// One table of methods per interface, shared by every object of that interface.
uint32_t com_vtable(const char *iface, const char *const *methods, const HostFn *impl, int n) {
  uint32_t vt = g_alloc(4 * (uint32_t)n, 1);
  for (int i = 0; i < n; i++) {
    char *name = malloc(strlen(iface) + strlen(methods[i]) + 3);
    sprintf(name, "%s::%s", iface, methods[i]);
    w32(vt + 4 * (uint32_t)i, rt_host_add(name, impl && impl[i] ? impl[i] : com_unimplemented));
  }
  return vt;
}
uint32_t com_new(uint32_t vt, uint32_t extra_bytes) {
  uint32_t obj = g_alloc(4 + extra_bytes, 1);
  w32(obj, vt);
  return obj;
}
uint32_t com_object(const char *iface, const char *const *methods, const HostFn *impl, int n, uint32_t extra_bytes) {
  return com_new(com_vtable(iface, methods, impl, n), extra_bytes);
}

// Methods take `this` as the first stack argument (stdcall).
static void unk_AddRef(Cpu *c) { RET(1, 2); }
static void unk_Release(Cpu *c) { RET(1, 1); }

// ---- IDirect3D8: what the adapter is and what it can do ------------------------------------------------------
enum { FMT_A8R8G8B8 = 21, FMT_X8R8G8B8 = 22, FMT_R5G6B5 = 23, FMT_X1R5G5B5 = 24, FMT_A1R5G5B5 = 25, FMT_A4R4G4B4 = 26, FMT_A8 = 28,
       FMT_L8 = 50, FMT_A8L8 = 51, FMT_D32 = 71, FMT_D24S8 = 75, FMT_D24X8 = 77, FMT_D16 = 80 };
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

static const struct { uint32_t w, h; } modes[] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {1600, 900}, {1920, 1080}};
#define NMODES (sizeof modes / sizeof *modes)

static void wfl(uint32_t a, float f) { memcpy(MEM + a, &f, 4); }

static void d3d_GetAdapterCount(Cpu *c) { RET(1, 1); }
static void d3d_GetAdapterIdentifier(Cpu *c) { // (this, adapter, flags, D3DADAPTER_IDENTIFIER8*)
  uint32_t o = ARG(3);
  memset(P(o), 0, 1068);
  strcpy(P(o), "webgpu.dll");
  strcpy(P(o + 512), ADAPTER_NAME);
  w32(o + 1024, 1); w32(o + 1028, 0x00060000);          // driver version
  w32(o + 1032, 0x10DE); w32(o + 1036, 0x0250);          // vendor, device
  RET(4, D3D_OK);
}
static void d3d_GetAdapterModeCount(Cpu *c) { RET(2, NMODES); }
static void d3d_EnumAdapterModes(Cpu *c) { // (this, adapter, mode, D3DDISPLAYMODE*)
  if (ARG(2) >= NMODES) RET(4, D3DERR_INVALIDCALL);
  w32(ARG(3), modes[ARG(2)].w); w32(ARG(3) + 4, modes[ARG(2)].h); w32(ARG(3) + 8, 60); w32(ARG(3) + 12, FMT_X8R8G8B8);
  RET(4, D3D_OK);
}
static void d3d_GetAdapterDisplayMode(Cpu *c) { // (this, adapter, D3DDISPLAYMODE*)
  w32(ARG(2), 1024); w32(ARG(2) + 4, 768); w32(ARG(2) + 8, 60); w32(ARG(2) + 12, FMT_X8R8G8B8);
  RET(3, D3D_OK);
}
static int fmt_ok(uint32_t f) {
  switch (f) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5: case FMT_A4R4G4B4: case FMT_A8:
    case FMT_L8: case FMT_A8L8: case FMT_D24S8: case FMT_D24X8: case FMT_D16:
      return 1;
  }
  return f == FOURCC('D', 'X', 'T', '1') || f == FOURCC('D', 'X', 'T', '3') || f == FOURCC('D', 'X', 'T', '5');
}
static void d3d_CheckDeviceType(Cpu *c) { // (this, adapter, type, display format, back buffer format, windowed)
  int ok = (ARG(3) == FMT_X8R8G8B8) && (ARG(4) == FMT_X8R8G8B8 || ARG(4) == FMT_A8R8G8B8);
  RET(6, ok ? D3D_OK : D3DERR_NOTAVAILABLE);
}
static void d3d_CheckDeviceFormat(Cpu *c) { // (this, adapter, type, adapter format, usage, resource type, format)
  if (rt_trace) fprintf(stderr, "  CheckDeviceFormat adapter=%u usage=%x rtype=%u format=%u (%08x) -> %s\n", ARG(3), ARG(4), ARG(5), ARG(6), ARG(6), fmt_ok(ARG(6)) ? "ok" : "no");
  RET(7, fmt_ok(ARG(6)) ? D3D_OK : D3DERR_NOTAVAILABLE);
}
static void d3d_CheckDeviceMultiSampleType(Cpu *c) { // (this, adapter, type, format, windowed, samples)
  RET(6, ARG(5) <= 1 ? D3D_OK : D3DERR_NOTAVAILABLE);
}
static void d3d_CheckDepthStencilMatch(Cpu *c) { RET(6, fmt_ok(ARG(5)) ? D3D_OK : D3DERR_NOTAVAILABLE); }
static void d3d_GetAdapterMonitor(Cpu *c) { RET(2, 0x00010001); }

// D3DCAPS8 of a hardware T&L card of the game's era (GeForce4 class): vertex shaders 1.1, pixel shaders 1.1.
// Texture address modes leave out BORDER and MIRRORONCE, which WebGPU does not have.
void d3d8_fill_caps(uint32_t o) {
  memset(P(o), 0, 212);
  w32(o + 0, 1);            // DeviceType: HAL
  w32(o + 8, 0x00020000);   // Caps
  w32(o + 12, 0x300A0000);  // Caps2: gamma, windowed, managed resources, dynamic textures
  w32(o + 16, 0x00000020);  // Caps3
  w32(o + 20, 0x80000001);  // PresentationIntervals: immediate, one
  w32(o + 24, 1);           // CursorCaps
  w32(o + 28, 0x001BBEF0);  // DevCaps: hardware T&L, pure device
  w32(o + 32, 0x00000FF2);  // PrimitiveMiscCaps
  w32(o + 36, 0x00736191);  // RasterCaps
  w32(o + 40, 0xFF);        // ZCmpCaps
  w32(o + 44, 0x1FFF);      // SrcBlendCaps
  w32(o + 48, 0x1FFF);      // DestBlendCaps
  w32(o + 52, 0xFF);        // AlphaCmpCaps
  w32(o + 56, 0x00084208);  // ShadeCaps
  w32(o + 60, 0x0001EC45);  // TextureCaps
  w32(o + 64, 0x07030700);  // TextureFilterCaps
  w32(o + 68, 0x03030300);  // CubeTextureFilterCaps
  w32(o + 72, 0x03030300);  // VolumeTextureFilterCaps
  w32(o + 76, 0x17);        // TextureAddressCaps: wrap, mirror, clamp, independent UV
  w32(o + 80, 0x17);        // VolumeTextureAddressCaps
  w32(o + 84, 0x1F);        // LineCaps
  w32(o + 88, 4096); w32(o + 92, 4096); w32(o + 96, 512); w32(o + 100, 8192); w32(o + 104, 4096); w32(o + 108, 16);
  wfl(o + 112, 1e10f);      // MaxVertexW
  wfl(o + 116, -1e8f); wfl(o + 120, -1e8f); wfl(o + 124, 1e8f); wfl(o + 128, 1e8f); // guard band
  w32(o + 136, 0xFF);       // StencilCaps
  w32(o + 140, 0x00180008); // FVFCaps: 8 texture coordinate sets
  w32(o + 144, 0x03FEFFFF); // TextureOpCaps
  w32(o + 148, 8);          // MaxTextureBlendStages
  w32(o + 152, 4);          // MaxSimultaneousTextures
  w32(o + 156, 0x7B);       // VertexProcessingCaps
  w32(o + 160, 8); w32(o + 164, 6); w32(o + 168, 4); w32(o + 172, 0);
  wfl(o + 176, 64.0f);      // MaxPointSize
  w32(o + 180, 0xFFFFF); w32(o + 184, 0xFFFFF); w32(o + 188, 16); w32(o + 192, 255);
  w32(o + 196, 0xFFFE0101); // VertexShaderVersion 1.1
  w32(o + 200, 96);         // MaxVertexShaderConst
  w32(o + 204, 0xFFFF0101); // PixelShaderVersion 1.1
  wfl(o + 208, 1.0f);       // MaxPixelShaderValue
}
static void d3d_GetDeviceCaps(Cpu *c) { d3d8_fill_caps(ARG(3)); RET(4, D3D_OK); } // (this, adapter, type, D3DCAPS8*)

static const char *const d3d8_methods[16] = {
  "QueryInterface", "AddRef", "Release", "RegisterSoftwareDevice", "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount",
  "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType", "CheckDeviceFormat", "CheckDeviceMultiSampleType",
  "CheckDepthStencilMatch", "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice"};

static void d_Direct3DCreate8(Cpu *c) { // (sdk version) -> IDirect3D8*
  static const HostFn impl[16] = {0, unk_AddRef, unk_Release, 0, d3d_GetAdapterCount, d3d_GetAdapterIdentifier, d3d_GetAdapterModeCount,
                                  d3d_EnumAdapterModes, d3d_GetAdapterDisplayMode, d3d_CheckDeviceType, d3d_CheckDeviceFormat,
                                  d3d_CheckDeviceMultiSampleType, d3d_CheckDepthStencilMatch, d3d_GetDeviceCaps, d3d_GetAdapterMonitor, d3d8_create_device};
  uint32_t obj = com_object("IDirect3D8", d3d8_methods, impl, 16, 0);
  fprintf(stderr, "Direct3DCreate8(%u) -> %08x\n", ARG(0), obj);
  RET(1, obj);
}

void d3d8_init(void) { rt_host_add("d3d8.dll!Direct3DCreate8", d_Direct3DCreate8); }
