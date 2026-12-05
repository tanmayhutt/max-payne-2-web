// IDirect3DDevice8 as the game sees it. This file keeps the device state the game sets and reads back.
// Nothing is drawn yet: the drawing back end (WebGPU in the browser) will read this state.
// Methods that are not written stop the run and name themselves.
#include "win32.h"
#include "d3d8.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct Light { int used, on; uint8_t data[104]; } Light;
static struct Device {
  uint32_t obj, d3d, refs;
  uint32_t adapter, devtype, hwnd, flags;
  uint32_t pp[13];              // D3DPRESENT_PARAMETERS
  uint32_t rs[256];             // render states
  uint32_t tss[8][32];          // texture stage states
  float xf[512][16];            // transforms
  uint8_t viewport[24], material[68];
  float clip[6][4];
  Light lights[64];
  uint8_t gamma[1536];
  uint32_t frames;
  int in_scene;
} dev;

static void dv_AddRef(Cpu *c) { RET(1, ++dev.refs); }
static void dv_Release(Cpu *c) { if (dev.refs) dev.refs--; RET(1, dev.refs); }
static void dv_TestCooperativeLevel(Cpu *c) { RET(1, D3D_OK); }
static void dv_GetAvailableTextureMem(Cpu *c) { RET(1, 512u << 20); }
static void dv_ResourceManagerDiscardBytes(Cpu *c) { RET(2, D3D_OK); }
static void dv_GetDirect3D(Cpu *c) { w32(ARG(1), dev.d3d); RET(2, D3D_OK); }
static void dv_GetDeviceCaps(Cpu *c) { d3d8_fill_caps(ARG(1)); RET(2, D3D_OK); }
static void dv_GetDisplayMode(Cpu *c) { // (this, D3DDISPLAYMODE*)
  uint32_t o = ARG(1);
  w32(o, dev.pp[0]); w32(o + 4, dev.pp[1]); w32(o + 8, 60); w32(o + 12, 22); // X8R8G8B8
  RET(2, D3D_OK);
}
static void dv_GetCreationParameters(Cpu *c) {
  uint32_t o = ARG(1);
  w32(o, dev.adapter); w32(o + 4, dev.devtype); w32(o + 8, dev.hwnd); w32(o + 12, dev.flags);
  RET(2, D3D_OK);
}
static void dv_SetCursorPosition(Cpu *c) { RET(4, 0); }
static void dv_ShowCursor(Cpu *c) { RET(2, 0); }
static void dv_Reset(Cpu *c) { // (this, D3DPRESENT_PARAMETERS*)
  for (int i = 0; i < 13; i++) dev.pp[i] = r32(ARG(1) + 4 * (uint32_t)i);
  fprintf(stderr, "IDirect3DDevice8::Reset %ux%u windowed=%u\n", dev.pp[0], dev.pp[1], dev.pp[7]);
  d3d8_res_reset(dev.obj, dev.pp);
  RET(2, D3D_OK);
}
uint32_t d3d8_frame;
static void dv_Present(Cpu *c) { dev.frames++; d3d8_frame++; RET(5, D3D_OK); }
static void dv_SetGammaRamp(Cpu *c) { memcpy(dev.gamma, P(ARG(2)), sizeof dev.gamma); RET(3, 0); }
static void dv_GetGammaRamp(Cpu *c) { memcpy(P(ARG(1)), dev.gamma, sizeof dev.gamma); RET(2, 0); }
static void dv_BeginScene(Cpu *c) { dev.in_scene = 1; RET(1, D3D_OK); }
static void dv_EndScene(Cpu *c) { dev.in_scene = 0; RET(1, D3D_OK); }
static void dv_Clear(Cpu *c) { RET(7, D3D_OK); } // (this, count, rects, flags, colour, z, stencil)

static void dv_SetTransform(Cpu *c) { // (this, which, D3DMATRIX*)
  if (ARG(1) < 512) memcpy(dev.xf[ARG(1)], P(ARG(2)), 64);
  RET(3, D3D_OK);
}
static void dv_GetTransform(Cpu *c) {
  if (ARG(1) >= 512) RET(3, D3DERR_INVALIDCALL);
  memcpy(P(ARG(2)), dev.xf[ARG(1)], 64);
  RET(3, D3D_OK);
}
static void dv_MultiplyTransform(Cpu *c) { // new = given * current
  if (ARG(1) >= 512) RET(3, D3DERR_INVALIDCALL);
  float a[16], r[16], *b = dev.xf[ARG(1)];
  memcpy(a, P(ARG(2)), 64);
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++) {
      float s = 0;
      for (int k = 0; k < 4; k++) s += a[4 * i + k] * b[4 * k + j];
      r[4 * i + j] = s;
    }
  memcpy(b, r, 64);
  RET(3, D3D_OK);
}
static void dv_SetViewport(Cpu *c) { memcpy(dev.viewport, P(ARG(1)), 24); RET(2, D3D_OK); }
static void dv_GetViewport(Cpu *c) { memcpy(P(ARG(1)), dev.viewport, 24); RET(2, D3D_OK); }
static void dv_SetMaterial(Cpu *c) { memcpy(dev.material, P(ARG(1)), 68); RET(2, D3D_OK); }
static void dv_GetMaterial(Cpu *c) { memcpy(P(ARG(1)), dev.material, 68); RET(2, D3D_OK); }
static void dv_SetLight(Cpu *c) { // (this, index, D3DLIGHT8*)
  if (ARG(1) >= 64) RET(3, D3DERR_INVALIDCALL);
  dev.lights[ARG(1)].used = 1;
  memcpy(dev.lights[ARG(1)].data, P(ARG(2)), 104);
  RET(3, D3D_OK);
}
static void dv_GetLight(Cpu *c) {
  if (ARG(1) >= 64 || !dev.lights[ARG(1)].used) RET(3, D3DERR_INVALIDCALL);
  memcpy(P(ARG(2)), dev.lights[ARG(1)].data, 104);
  RET(3, D3D_OK);
}
static void dv_LightEnable(Cpu *c) {
  if (ARG(1) >= 64) RET(3, D3DERR_INVALIDCALL);
  dev.lights[ARG(1)].on = ARG(2) != 0;
  RET(3, D3D_OK);
}
static void dv_GetLightEnable(Cpu *c) {
  if (ARG(1) >= 64) RET(3, D3DERR_INVALIDCALL);
  w32(ARG(2), (uint32_t)dev.lights[ARG(1)].on);
  RET(3, D3D_OK);
}
static void dv_SetClipPlane(Cpu *c) {
  if (ARG(1) >= 6) RET(3, D3DERR_INVALIDCALL);
  memcpy(dev.clip[ARG(1)], P(ARG(2)), 16);
  RET(3, D3D_OK);
}
static void dv_GetClipPlane(Cpu *c) {
  if (ARG(1) >= 6) RET(3, D3DERR_INVALIDCALL);
  memcpy(P(ARG(2)), dev.clip[ARG(1)], 16);
  RET(3, D3D_OK);
}
static void dv_SetRenderState(Cpu *c) { if (ARG(1) < 256) dev.rs[ARG(1)] = ARG(2); RET(3, D3D_OK); }
static void dv_GetRenderState(Cpu *c) { w32(ARG(2), ARG(1) < 256 ? dev.rs[ARG(1)] : 0); RET(3, D3D_OK); }
static void dv_SetTextureStageState(Cpu *c) { // (this, stage, type, value)
  if (ARG(1) < 8 && ARG(2) < 32) dev.tss[ARG(1)][ARG(2)] = ARG(3);
  RET(4, D3D_OK);
}
static void dv_GetTextureStageState(Cpu *c) {
  w32(ARG(3), ARG(1) < 8 && ARG(2) < 32 ? dev.tss[ARG(1)][ARG(2)] : 0);
  RET(4, D3D_OK);
}
static void dv_ValidateDevice(Cpu *c) { w32(ARG(1), 1); RET(2, D3D_OK); }

// The values Direct3D 8 starts with, for the states a game may read before setting them.
static void default_state(void) {
  static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  for (int i = 0; i < 512; i++) memcpy(dev.xf[i], ident, 64);
  uint32_t *r = dev.rs;
  float one = 1.0f, f64 = 64.0f;
  uint32_t one_bits, f64_bits;
  memcpy(&one_bits, &one, 4);
  memcpy(&f64_bits, &f64, 4);
  r[7] = 1;          // ZENABLE
  r[8] = 3;          // FILLMODE solid
  r[9] = 2;          // SHADEMODE gouraud
  r[14] = 1;         // ZWRITEENABLE
  r[16] = 1;         // LASTPIXEL
  r[19] = 2;         // SRCBLEND one
  r[20] = 1;         // DESTBLEND zero
  r[22] = 3;         // CULLMODE counter-clockwise
  r[23] = 4;         // ZFUNC less or equal
  r[25] = 8;         // ALPHAFUNC always
  r[36] = one_bits;  // FOGEND
  r[37] = one_bits;  // FOGDENSITY
  r[53] = 1; r[54] = 1; r[55] = 1; r[56] = 8; // stencil fail, zfail, pass: keep; func: always
  r[58] = 0xFFFFFFFF; r[59] = 0xFFFFFFFF;     // stencil masks
  r[60] = 0xFFFFFFFF;                         // TEXTUREFACTOR
  r[136] = 1;        // CLIPPING
  r[137] = 1;        // LIGHTING
  r[141] = 1;        // COLORVERTEX
  r[142] = 1;        // LOCALVIEWER
  r[145] = 1;        // DIFFUSEMATERIALSOURCE colour 1
  r[146] = 2;        // SPECULARMATERIALSOURCE colour 2
  r[154] = one_bits; // POINTSIZE
  r[158] = one_bits; // POINTSCALE_A
  r[161] = 1;        // MULTISAMPLEANTIALIAS
  r[162] = 0xFFFFFFFF; // MULTISAMPLEMASK
  r[165] = 1;        // PATCHSEGMENTS
  r[166] = f64_bits; // POINTSIZE_MAX
  r[168] = 0xF;      // COLORWRITEENABLE
  r[171] = 1;        // BLENDOP add
  for (uint32_t s = 0; s < 8; s++) {
    uint32_t *t = dev.tss[s];
    t[1] = s ? 1 : 4; // COLOROP: modulate on stage 0, disabled after
    t[2] = 2;         // COLORARG1 texture
    t[3] = 1;         // COLORARG2 current
    t[4] = s ? 1 : 2; // ALPHAOP: select arg 1 on stage 0
    t[5] = 2; t[6] = 1;
    t[11] = s;        // TEXCOORDINDEX
    t[13] = 1; t[14] = 1; t[25] = 1; // address modes: wrap
    t[16] = 1; t[17] = 1;            // mag, min filter: point
    t[21] = 1;                       // MAXANISOTROPY
    t[26] = 1; t[27] = 1;            // COLORARG0, ALPHAARG0 current
    t[28] = 1;                       // RESULTARG current
  }
  for (int i = 0; i < 256; i++)
    for (int k = 0; k < 3; k++) { dev.gamma[2 * (256 * k + i)] = (uint8_t)i; dev.gamma[2 * (256 * k + i) + 1] = (uint8_t)i; }
}

static const char *const dev_methods[97] = {
  "QueryInterface", "AddRef", "Release", "TestCooperativeLevel", "GetAvailableTextureMem", "ResourceManagerDiscardBytes", "GetDirect3D",
  "GetDeviceCaps", "GetDisplayMode", "GetCreationParameters", "SetCursorProperties", "SetCursorPosition", "ShowCursor",
  "CreateAdditionalSwapChain", "Reset", "Present", "GetBackBuffer", "GetRasterStatus", "SetGammaRamp", "GetGammaRamp", "CreateTexture",
  "CreateVolumeTexture", "CreateCubeTexture", "CreateVertexBuffer", "CreateIndexBuffer", "CreateRenderTarget", "CreateDepthStencilSurface",
  "CreateImageSurface", "CopyRects", "UpdateTexture", "GetFrontBuffer", "SetRenderTarget", "GetRenderTarget", "GetDepthStencilSurface",
  "BeginScene", "EndScene", "Clear", "SetTransform", "GetTransform", "MultiplyTransform", "SetViewport", "GetViewport", "SetMaterial",
  "GetMaterial", "SetLight", "GetLight", "LightEnable", "GetLightEnable", "SetClipPlane", "GetClipPlane", "SetRenderState", "GetRenderState",
  "BeginStateBlock", "EndStateBlock", "ApplyStateBlock", "CaptureStateBlock", "DeleteStateBlock", "CreateStateBlock", "SetClipStatus",
  "GetClipStatus", "GetTexture", "SetTexture", "GetTextureStageState", "SetTextureStageState", "ValidateDevice", "GetInfo",
  "SetPaletteEntries", "GetPaletteEntries", "SetCurrentTexturePalette", "GetCurrentTexturePalette", "DrawPrimitive", "DrawIndexedPrimitive",
  "DrawPrimitiveUP", "DrawIndexedPrimitiveUP", "ProcessVertices", "CreateVertexShader", "SetVertexShader", "GetVertexShader",
  "DeleteVertexShader", "SetVertexShaderConstant", "GetVertexShaderConstant", "GetVertexShaderDeclaration", "GetVertexShaderFunction",
  "SetStreamSource", "GetStreamSource", "SetIndices", "GetIndices", "CreatePixelShader", "SetPixelShader", "GetPixelShader",
  "DeletePixelShader", "SetPixelShaderConstant", "GetPixelShaderConstant", "GetPixelShaderFunction", "DrawRectPatch", "DrawTriPatch",
  "DeletePatch"};

void d3d8_create_device(Cpu *c) { // IDirect3D8::CreateDevice(this, adapter, type, window, behaviour flags, D3DPRESENT_PARAMETERS*, device**)
  static HostFn impl[97];
  impl[1] = dv_AddRef; impl[2] = dv_Release; impl[3] = dv_TestCooperativeLevel; impl[4] = dv_GetAvailableTextureMem;
  impl[5] = dv_ResourceManagerDiscardBytes; impl[6] = dv_GetDirect3D; impl[7] = dv_GetDeviceCaps; impl[8] = dv_GetDisplayMode;
  impl[9] = dv_GetCreationParameters; impl[11] = dv_SetCursorPosition; impl[12] = dv_ShowCursor; impl[14] = dv_Reset; impl[15] = dv_Present;
  impl[18] = dv_SetGammaRamp; impl[19] = dv_GetGammaRamp; impl[34] = dv_BeginScene; impl[35] = dv_EndScene; impl[36] = dv_Clear;
  impl[37] = dv_SetTransform; impl[38] = dv_GetTransform; impl[39] = dv_MultiplyTransform; impl[40] = dv_SetViewport;
  impl[41] = dv_GetViewport; impl[42] = dv_SetMaterial; impl[43] = dv_GetMaterial; impl[44] = dv_SetLight; impl[45] = dv_GetLight;
  impl[46] = dv_LightEnable; impl[47] = dv_GetLightEnable; impl[48] = dv_SetClipPlane; impl[49] = dv_GetClipPlane;
  impl[50] = dv_SetRenderState; impl[51] = dv_GetRenderState; impl[62] = dv_GetTextureStageState; impl[63] = dv_SetTextureStageState;
  impl[64] = dv_ValidateDevice;
  d3d8_res_methods(impl);
  uint32_t pp = ARG(5);
  if (dev.obj) { fprintf(stderr, "IDirect3D8::CreateDevice: a device already exists\n"); RET(7, D3DERR_INVALIDCALL); }
  memset(&dev, 0, sizeof dev);
  dev.d3d = ARG(0); dev.adapter = ARG(1); dev.devtype = ARG(2); dev.hwnd = ARG(3); dev.flags = ARG(4);
  for (int i = 0; i < 13; i++) dev.pp[i] = r32(pp + 4 * (uint32_t)i);
  if (!dev.pp[3]) { dev.pp[3] = 1; w32(pp + 12, 1); } // back buffer count
  default_state();
  uint32_t vp[6] = {0, 0, dev.pp[0], dev.pp[1], 0, 0};
  memcpy(dev.viewport, vp, 24);
  float one = 1.0f;
  memcpy(dev.viewport + 20, &one, 4);
  dev.refs = 1;
  dev.obj = com_object("IDirect3DDevice8", dev_methods, impl, 97, 0);
  fprintf(stderr, "IDirect3D8::CreateDevice type=%u window=%x flags=%x: %ux%u format=%u back buffers=%u multisample=%u swap=%u windowed=%u depth=%u/%u refresh=%u interval=%x\n",
          dev.devtype, dev.hwnd, dev.flags, dev.pp[0], dev.pp[1], dev.pp[2], dev.pp[3], dev.pp[4], dev.pp[5], dev.pp[7], dev.pp[8], dev.pp[9],
          dev.pp[11], dev.pp[12]);
  d3d8_res_reset(dev.obj, dev.pp);
  w32(ARG(6), dev.obj);
  RET(7, D3D_OK);
}
