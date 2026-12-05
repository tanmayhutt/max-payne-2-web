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

// ---- shared state: what the game has set, for the drawing back end --------------------------------------------
typedef struct Light { int used, on; uint8_t data[104]; } Light;
struct Device {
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
};
extern struct Device d3d_dev;
enum { K_SURFACE = 1, K_VOLUME = 2, K_TEXTURE = 3, K_VOLTEX = 4, K_CUBE = 5, K_VB = 6, K_IB = 7 };
typedef struct Res {
  uint8_t kind, live;
  uint32_t obj, refs, w, h, d, levels, format, usage, pool, fvf, size, pitch, lod, priority;
  uint32_t mem;      // guest memory holding the content, allocated at the first lock
  int parent;        // surface: the texture it is a level of, or -1
  int *subs;         // texture: its surfaces, face * levels + level
  uint32_t version;  // bumped at every unlock, so a back end knows when to upload again
} Res;
extern Res *d3d_res;
extern int d3d_res_n;

// What is bound for drawing.
struct Bind {
  int tex[8], vb[16], ib, rt, ds, backbuffer, depth;
  uint32_t stride[16], base_index, vshader, pshader;
  float vconst[256][4], pconst[16][4];
  uint64_t draws, prims;
};
extern struct Bind d3d_st;

typedef struct Shader { int live; uint32_t *code, ncode, *decl, ndecl; } Shader;
extern Shader *d3d_vshaders, *d3d_pshaders;
extern int d3d_vshader_n, d3d_pshader_n;


// ---- drawing back end (d3d8gl.c) -----------------------------------------------------------------------------
enum { DRAW_ARRAYS, DRAW_INDEXED, DRAW_UP, DRAW_INDEXED_UP };
typedef struct DrawCall { int kind; uint32_t type, prims, first, min_index, nverts, data, stride, index_data, index_format; } DrawCall;
void gfx_draw(const DrawCall *d);
void gfx_clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t colour, float z, uint32_t stencil);
void gfx_present(void);
void gfx_resource_freed(int index);   // a resource index is about to be reused
void gfx_read_front(uint8_t *dst, uint32_t w, uint32_t h, uint32_t pitch); // last presented picture, A8R8G8B8
uint32_t d3d8_fmt_block(uint32_t format); // bytes per 4x4 block for compressed formats, else 0
uint32_t d3d8_fmt_bytes(uint32_t format); // bytes per pixel otherwise
extern uint32_t d3d8_frame; // frames presented so far
#endif
