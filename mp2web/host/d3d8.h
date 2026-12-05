#ifndef D3D8_H
#define D3D8_H
#include "win32.h"
#define D3D_OK 0u
#define D3DERR_NOTAVAILABLE 0x8876086Au
#define D3DERR_INVALIDCALL 0x8876086Cu
void d3d8_fill_caps(uint32_t caps);  // D3DCAPS8 for the one adapter
void d3d8_create_device(Cpu *c);     // IDirect3D8::CreateDevice
// Resources and drawing (d3d8res.c): fills in its IDirect3DDevice8 methods; (re)creates the back buffer and depth buffer.
void d3d8_res_methods(HostFn *impl);
void d3d8_res_reset(uint32_t device, const uint32_t *present_parameters);
extern uint32_t d3d8_frame; // frames presented so far
#endif
