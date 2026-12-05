// Direct3D 8 resources: surfaces, textures, vertex and index buffers, shaders, and what is bound for drawing.
// The game locks a resource, writes into guest memory, and unlocks it. That memory is the resource's content.
// Draw calls are counted, not drawn: the drawing back end comes later and will read everything from here.
#include "win32.h"
#include "d3d8.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

Res *d3d_res;
int d3d_res_n;
struct Bind d3d_st;
Shader *d3d_vshaders, *d3d_pshaders;
int d3d_vshader_n, d3d_pshader_n;
static uint32_t device;
static uint32_t vt_surface, vt_texture, vt_cube, vt_voltex, vt_vb, vt_ib;
#define res d3d_res
#define res_n d3d_res_n
#define st d3d_st
#define vshaders d3d_vshaders
#define pshaders d3d_pshaders
#define vshader_n d3d_vshader_n
#define pshader_n d3d_pshader_n

#define fmt_block d3d8_fmt_block
#define fmt_bytes d3d8_fmt_bytes

// ---- formats -------------------------------------------------------------------------------------------------
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
uint32_t d3d8_fmt_block(uint32_t f) { // bytes per 4x4 block for compressed formats, else 0
  if (f == FOURCC('D', 'X', 'T', '1')) return 8;
  if (f == FOURCC('D', 'X', 'T', '2') || f == FOURCC('D', 'X', 'T', '3') || f == FOURCC('D', 'X', 'T', '4') || f == FOURCC('D', 'X', 'T', '5')) return 16;
  return 0;
}
uint32_t d3d8_fmt_bytes(uint32_t f) {
  switch (f) {
    case 21: case 22: case 62: case 63: case 64: case 71: case 75: case 77: case 79: return 4;
    case 20: return 3;
    case 23: case 24: case 25: case 26: case 29: case 30: case 40: case 51: case 60: case 61: case 70: case 73: case 80: return 2;
    case 28: case 41: case 50: case 52: return 1;
  }
  if (f == FOURCC('U', 'Y', 'V', 'Y') || f == FOURCC('Y', 'U', 'Y', '2')) return 2;
  fprintf(stderr, "d3d8: unknown pixel format %u (%08x), assuming 4 bytes\n", f, f);
  return 4;
}
static uint32_t dim(uint32_t v, uint32_t level) { v >>= level; return v ? v : 1; }
static void surf_layout(uint32_t format, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *size) {
  uint32_t b = fmt_block(format);
  if (b) { *pitch = ((w + 3) / 4) * b; *size = *pitch * ((h + 3) / 4); }
  else { *pitch = w * fmt_bytes(format); *size = *pitch * h; }
}

// ---- objects -------------------------------------------------------------------------------------------------
static int res_new(int kind, uint32_t vt) {
  int i;
  for (i = 0; i < res_n; i++) if (!res[i].live) break;
  if (i == res_n) { res = realloc(res, (size_t)(res_n + 1) * sizeof *res); res_n++; }
  memset(&res[i], 0, sizeof *res);
  res[i].kind = (uint8_t)kind;
  res[i].live = 1;
  res[i].refs = 1;
  res[i].parent = -1;
  res[i].obj = com_new(vt, 4);
  w32(res[i].obj + 4, (uint32_t)i);
  return i;
}
static Res *res_at(Cpu *c, uint32_t obj, const char *what) {
  uint32_t i = obj ? r32(obj + 4) : 0xFFFFFFFFu;
  if (i >= (uint32_t)res_n || !res[i].live || res[i].obj != obj) {
    char msg[120];
    snprintf(msg, sizeof msg, "%s: %08x is not a live Direct3D resource", what, obj);
    rt_trap(c, r32(c->esp), msg);
  }
  return &res[i];
}
#define THIS(what) Res *r = res_at(c, ARG(0), what)
static int res_index(Cpu *c, uint32_t obj, const char *what) { return obj ? (int)(res_at(c, obj, what) - res) : -1; }
static uint32_t res_obj(int i) { return i >= 0 ? res[i].obj : 0; }
static uint32_t res_mem(Res *r) {
  if (!r->mem) r->mem = g_alloc(r->size ? r->size : 4, 1);
  return r->mem;
}
static void res_free(int i) {
  Res *r = &res[i];
  for (int k = 0; r->subs && k < (int)(r->levels * (r->kind == K_CUBE ? 6 : 1)); k++) res_free(r->subs[k]);
  free(r->subs);
  gfx_resource_freed(i);
  if (r->mem) g_free(r->mem);
  g_free(r->obj);
  for (int k = 0; k < 8; k++) if (st.tex[k] == i) st.tex[k] = -1;
  for (int k = 0; k < 16; k++) if (st.vb[k] == i) st.vb[k] = -1;
  if (st.ib == i) st.ib = -1;
  r->live = 0;
}

static int new_surface(uint32_t w, uint32_t h, uint32_t format, uint32_t usage, uint32_t pool, int parent) {
  int i = res_new(K_SURFACE, vt_surface);
  Res *r = &res[i];
  r->w = w; r->h = h; r->format = format; r->usage = usage; r->pool = pool; r->parent = parent; r->levels = 1;
  surf_layout(format, w, h, &r->pitch, &r->size);
  return i;
}
static uint32_t full_chain(uint32_t w, uint32_t h, uint32_t d) {
  uint32_t n = 1;
  while (w > 1 || h > 1 || d > 1) { w >>= 1; h >>= 1; d >>= 1; n++; }
  return n;
}

// ---- methods every resource has ------------------------------------------------------------------------------
static void r_QueryInterface(Cpu *c) { THIS("QueryInterface"); r->refs++; w32(ARG(2), r->obj); RET(3, D3D_OK); }
static void r_AddRef(Cpu *c) {
  THIS("AddRef");
  if (r->parent >= 0) RET(1, ++res[r->parent].refs); // a texture level lives and dies with its texture
  RET(1, ++r->refs);
}
static void r_Release(Cpu *c) {
  THIS("Release");
  if (r->parent >= 0) r = &res[r->parent];
  uint32_t n = r->refs ? --r->refs : 0;
  if (!n) res_free((int)(r - res));
  RET(1, n);
}
static void r_GetDevice(Cpu *c) { w32(ARG(1), device); RET(2, D3D_OK); }
static void r_SetPrivateData(Cpu *c) { RET(5, D3D_OK); }
static void r_GetPrivateData(Cpu *c) { RET(4, 0x88760866u); } // D3DERR_NOTFOUND
static void r_FreePrivateData(Cpu *c) { RET(2, D3D_OK); }
static void r_SetPriority(Cpu *c) { THIS("SetPriority"); uint32_t old = r->priority; r->priority = ARG(1); RET(2, old); }
static void r_GetPriority(Cpu *c) { THIS("GetPriority"); RET(1, r->priority); }
static void r_PreLoad(Cpu *c) { RET(1, 0); }
static void r_GetType(Cpu *c) { THIS("GetType"); RET(1, r->kind); }
static void r_SetLOD(Cpu *c) { THIS("SetLOD"); uint32_t old = r->lod; r->lod = ARG(1); RET(2, old); }
static void r_GetLOD(Cpu *c) { THIS("GetLOD"); RET(1, r->lod); }
static void r_GetLevelCount(Cpu *c) { THIS("GetLevelCount"); RET(1, r->levels); }

// ---- surfaces ------------------------------------------------------------------------------------------------
static void put_surface_desc(uint32_t o, const Res *s) { // D3DSURFACE_DESC
  w32(o, s->format); w32(o + 4, K_SURFACE); w32(o + 8, s->usage); w32(o + 12, s->pool); w32(o + 16, s->size);
  w32(o + 20, 0); w32(o + 24, s->w); w32(o + 28, s->h);
}
static void lock_rect(Res *s, uint32_t out, uint32_t rect) { // D3DLOCKED_RECT { pitch, bits }
  uint32_t p = res_mem(s);
  if (rect) {
    uint32_t left = r32(rect), top = r32(rect + 4), b = fmt_block(s->format);
    p += b ? (top / 4) * s->pitch + (left / 4) * b : top * s->pitch + left * fmt_bytes(s->format);
  }
  w32(out, s->pitch);
  w32(out + 4, p);
}
static void s_GetContainer(Cpu *c) { // (this, interface id, object**)
  THIS("GetContainer");
  if (r->parent < 0) { w32(ARG(2), device); RET(3, D3D_OK); }
  res[r->parent].refs++;
  w32(ARG(2), res[r->parent].obj);
  RET(3, D3D_OK);
}
static void s_GetDesc(Cpu *c) { THIS("IDirect3DSurface8::GetDesc"); put_surface_desc(ARG(1), r); RET(2, D3D_OK); }
static void s_LockRect(Cpu *c) { THIS("IDirect3DSurface8::LockRect"); lock_rect(r, ARG(1), ARG(2)); RET(4, D3D_OK); } // (this, out, rect, flags)
static void s_UnlockRect(Cpu *c) {
  THIS("IDirect3DSurface8::UnlockRect");
  r->version++;
  if (r->parent >= 0) res[r->parent].version++;
  RET(1, D3D_OK);
}

// ---- textures ------------------------------------------------------------------------------------------------
static Res *level_of(Cpu *c, Res *t, uint32_t face, uint32_t level, const char *what) {
  if (level >= t->levels || face >= (t->kind == K_CUBE ? 6u : 1u)) rt_trap(c, r32(c->esp), what);
  return &res[t->subs[face * t->levels + level]];
}
static void t_GetLevelDesc(Cpu *c) { THIS("GetLevelDesc"); put_surface_desc(ARG(2), level_of(c, r, 0, ARG(1), "GetLevelDesc: no such level")); RET(3, D3D_OK); }
static void t_GetSurfaceLevel(Cpu *c) { // (this, level, surface**)
  THIS("GetSurfaceLevel");
  Res *s = level_of(c, r, 0, ARG(1), "GetSurfaceLevel: no such level");
  r->refs++;
  w32(ARG(2), s->obj);
  RET(3, D3D_OK);
}
static void t_LockRect(Cpu *c) { // (this, level, out, rect, flags)
  THIS("IDirect3DTexture8::LockRect");
  lock_rect(level_of(c, r, 0, ARG(1), "LockRect: no such level"), ARG(2), ARG(3));
  RET(5, D3D_OK);
}
static void t_UnlockRect(Cpu *c) {
  THIS("IDirect3DTexture8::UnlockRect");
  level_of(c, r, 0, ARG(1), "UnlockRect: no such level")->version++;
  r->version++;
  RET(2, D3D_OK);
}
static void t_AddDirtyRect(Cpu *c) { THIS("AddDirtyRect"); r->version++; RET(2, D3D_OK); }
static void cu_GetCubeMapSurface(Cpu *c) { // (this, face, level, surface**)
  THIS("GetCubeMapSurface");
  Res *s = level_of(c, r, ARG(1), ARG(2), "GetCubeMapSurface: no such face or level");
  r->refs++;
  w32(ARG(3), s->obj);
  RET(4, D3D_OK);
}
static void cu_LockRect(Cpu *c) { // (this, face, level, out, rect, flags)
  THIS("IDirect3DCubeTexture8::LockRect");
  lock_rect(level_of(c, r, ARG(1), ARG(2), "LockRect: no such face or level"), ARG(3), ARG(4));
  RET(6, D3D_OK);
}
static void cu_UnlockRect(Cpu *c) {
  THIS("IDirect3DCubeTexture8::UnlockRect");
  level_of(c, r, ARG(1), ARG(2), "UnlockRect: no such face or level")->version++;
  r->version++;
  RET(3, D3D_OK);
}
static void cu_AddDirtyRect(Cpu *c) { THIS("AddDirtyRect"); r->version++; RET(3, D3D_OK); }

static int new_texture(int kind, uint32_t vt, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t format, uint32_t pool) {
  int i = res_new(kind, vt);
  uint32_t faces = kind == K_CUBE ? 6 : 1;
  if (!levels) levels = full_chain(w, h, 1);
  int *subs = malloc(sizeof(int) * faces * levels);
  for (uint32_t f = 0; f < faces; f++)
    for (uint32_t l = 0; l < levels; l++) subs[f * levels + l] = new_surface(dim(w, l), dim(h, l), format, usage, pool, i);
  Res *r = &res[i]; // after new_surface, which may move the array
  r->w = w; r->h = h; r->levels = levels; r->usage = usage; r->format = format; r->pool = pool; r->subs = subs;
  return i;
}
static void dv_CreateTexture(Cpu *c) { // (this, width, height, levels, usage, format, pool, texture**)
  int i = new_texture(K_TEXTURE, vt_texture, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6));
  w32(ARG(7), res[i].obj);
  RET(8, D3D_OK);
}
static void dv_CreateCubeTexture(Cpu *c) { // (this, edge, levels, usage, format, pool, texture**)
  int i = new_texture(K_CUBE, vt_cube, ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5));
  w32(ARG(6), res[i].obj);
  RET(7, D3D_OK);
}

// Volume textures keep every level in one block of guest memory; a level is locked as a box.
static uint32_t vol_offset(const Res *r, uint32_t level, uint32_t *row, uint32_t *slice) {
  uint32_t off = 0;
  for (uint32_t l = 0;; l++) {
    uint32_t pitch, size;
    surf_layout(r->format, dim(r->w, l), dim(r->h, l), &pitch, &size);
    if (l == level) { *row = pitch; *slice = size; return off; }
    off += size * dim(r->d, l);
  }
}
static void vo_GetLevelDesc(Cpu *c) { // D3DVOLUME_DESC
  THIS("IDirect3DVolumeTexture8::GetLevelDesc");
  uint32_t o = ARG(2), l = ARG(1), row, slice;
  vol_offset(r, l, &row, &slice);
  w32(o, r->format); w32(o + 4, K_VOLUME); w32(o + 8, r->usage); w32(o + 12, r->pool); w32(o + 16, slice * dim(r->d, l));
  w32(o + 20, dim(r->w, l)); w32(o + 24, dim(r->h, l)); w32(o + 28, dim(r->d, l));
  RET(3, D3D_OK);
}
static void vo_LockBox(Cpu *c) { // (this, level, D3DLOCKED_BOX*, box, flags)
  THIS("IDirect3DVolumeTexture8::LockBox");
  if (ARG(1) >= r->levels) rt_trap(c, r32(c->esp), "LockBox: no such level");
  uint32_t row, slice, p = res_mem(r) + vol_offset(r, ARG(1), &row, &slice), box = ARG(3);
  if (box) p += r32(box + 16) * slice + r32(box + 4) * row + r32(box) * fmt_bytes(r->format); // front, top, left
  w32(ARG(2), row); w32(ARG(2) + 4, slice); w32(ARG(2) + 8, p);
  RET(5, D3D_OK);
}
static void vo_UnlockBox(Cpu *c) { THIS("IDirect3DVolumeTexture8::UnlockBox"); r->version++; RET(2, D3D_OK); }
static void vo_AddDirtyBox(Cpu *c) { THIS("AddDirtyBox"); r->version++; RET(2, D3D_OK); }
static void dv_CreateVolumeTexture(Cpu *c) { // (this, width, height, depth, levels, usage, format, pool, texture**)
  int i = res_new(K_VOLTEX, vt_voltex);
  Res *r = &res[i];
  r->w = ARG(1); r->h = ARG(2); r->d = ARG(3); r->levels = ARG(4) ? ARG(4) : full_chain(r->w, r->h, r->d);
  r->usage = ARG(5); r->format = ARG(6); r->pool = ARG(7);
  uint32_t row, slice;
  r->size = vol_offset(r, r->levels, &row, &slice);
  w32(ARG(8), r->obj);
  RET(9, D3D_OK);
}

// ---- vertex and index buffers --------------------------------------------------------------------------------
static void b_Lock(Cpu *c) { // (this, offset, size, data**, flags)
  THIS("buffer Lock");
  if (ARG(1) > r->size) rt_trap(c, r32(c->esp), "buffer Lock: offset past the end");
  w32(ARG(3), res_mem(r) + ARG(1));
  RET(5, D3D_OK);
}
static void b_Unlock(Cpu *c) { THIS("buffer Unlock"); r->version++; RET(1, D3D_OK); }
static void b_GetDesc(Cpu *c) { // D3DVERTEXBUFFER_DESC or D3DINDEXBUFFER_DESC
  THIS("buffer GetDesc");
  uint32_t o = ARG(1);
  w32(o, r->format); w32(o + 4, r->kind); w32(o + 8, r->usage); w32(o + 12, r->pool); w32(o + 16, r->size);
  if (r->kind == K_VB) w32(o + 20, r->fvf);
  RET(2, D3D_OK);
}
static void dv_CreateVertexBuffer(Cpu *c) { // (this, bytes, usage, fvf, pool, buffer**)
  int i = res_new(K_VB, vt_vb);
  Res *r = &res[i];
  r->size = ARG(1); r->usage = ARG(2); r->fvf = ARG(3); r->pool = ARG(4); r->format = 100; // D3DFMT_VERTEXDATA
  w32(ARG(5), r->obj);
  RET(6, D3D_OK);
}
static void dv_CreateIndexBuffer(Cpu *c) { // (this, bytes, usage, format, pool, buffer**)
  int i = res_new(K_IB, vt_ib);
  Res *r = &res[i];
  r->size = ARG(1); r->usage = ARG(2); r->format = ARG(3); r->pool = ARG(4);
  w32(ARG(5), r->obj);
  RET(6, D3D_OK);
}

// ---- device: surfaces and targets ----------------------------------------------------------------------------
static void give(Cpu *c, int i, uint32_t out) { // hand out a reference
  (void)c;
  if (i >= 0) { Res *r = &res[i]; if (r->parent >= 0) r = &res[r->parent]; r->refs++; }
  w32(out, res_obj(i));
}
static void dv_GetBackBuffer(Cpu *c) { give(c, st.backbuffer, ARG(3)); RET(4, D3D_OK); } // (this, index, type, surface**)
static void dv_GetRenderTarget(Cpu *c) { give(c, st.rt, ARG(1)); RET(2, D3D_OK); }
static void dv_GetDepthStencilSurface(Cpu *c) {
  give(c, st.ds, ARG(1));
  RET(2, st.ds >= 0 ? D3D_OK : 0x88760866u); // D3DERR_NOTFOUND
}
static void dv_SetRenderTarget(Cpu *c) { // (this, target or null to keep, depth buffer or null for none)
  if (ARG(1)) st.rt = res_index(c, ARG(1), "SetRenderTarget");
  st.ds = res_index(c, ARG(2), "SetRenderTarget");
  RET(3, D3D_OK);
}
static void dv_CreateRenderTarget(Cpu *c) { // (this, width, height, format, multisample, lockable, surface**)
  w32(ARG(6), res[new_surface(ARG(1), ARG(2), ARG(3), 1, 0, -1)].obj);
  RET(7, D3D_OK);
}
static void dv_CreateDepthStencilSurface(Cpu *c) { // (this, width, height, format, multisample, surface**)
  w32(ARG(5), res[new_surface(ARG(1), ARG(2), ARG(3), 2, 0, -1)].obj);
  RET(6, D3D_OK);
}
static void dv_CreateImageSurface(Cpu *c) { // (this, width, height, format, surface**)
  w32(ARG(4), res[new_surface(ARG(1), ARG(2), ARG(3), 0, 3, -1)].obj);
  RET(5, D3D_OK);
}
static void copy_rect(Res *src, Res *dst, uint32_t sl, uint32_t stop, uint32_t sr, uint32_t sb, uint32_t dl, uint32_t dtop) {
  uint32_t b = fmt_block(src->format), px = b ? b : fmt_bytes(src->format), div = b ? 4 : 1;
  uint32_t rows = (sb - stop + div - 1) / div, bytes = ((sr - sl + div - 1) / div) * px;
  uint8_t *s = MEM + res_mem(src) + (stop / div) * src->pitch + (sl / div) * px;
  uint8_t *d = MEM + res_mem(dst) + (dtop / div) * dst->pitch + (dl / div) * px;
  for (uint32_t y = 0; y < rows; y++) memmove(d + (size_t)y * dst->pitch, s + (size_t)y * src->pitch, bytes);
}
static void dv_CopyRects(Cpu *c) { // (this, source, rects, count, destination, points)
  Res *src = res_at(c, ARG(1), "CopyRects source"), *dst = res_at(c, ARG(4), "CopyRects destination");
  if (src->format != dst->format) RET(6, D3DERR_INVALIDCALL);
  uint32_t rects = ARG(2), n = ARG(3), pts = ARG(5);
  if (!rects) copy_rect(src, dst, 0, 0, src->w, src->h, 0, 0);
  for (uint32_t i = 0; rects && i < n; i++) {
    uint32_t q = rects + 16 * i, l = r32(q), t = r32(q + 4);
    copy_rect(src, dst, l, t, r32(q + 8), r32(q + 12), pts ? r32(pts + 8 * i) : l, pts ? r32(pts + 8 * i + 4) : t);
  }
  dst->version++;
  if (dst->parent >= 0) res[dst->parent].version++;
  RET(6, D3D_OK);
}
static void dv_GetFrontBuffer(Cpu *c) { // (this, destination): a copy of the screen, A8R8G8B8 (for save thumbnails)
  Res *dst = res_at(c, ARG(1), "GetFrontBuffer destination");
  if (dst->format != 21) RET(2, D3DERR_INVALIDCALL);
  gfx_read_front(MEM + res_mem(dst), dst->w, dst->h, dst->pitch);
  dst->version++;
  if (dst->parent >= 0) res[dst->parent].version++;
  RET(2, D3D_OK);
}
static void dv_UpdateTexture(Cpu *c) { // (this, source, destination): copy matching levels
  Res *src = res_at(c, ARG(1), "UpdateTexture source"), *dst = res_at(c, ARG(2), "UpdateTexture destination");
  if (!src->subs || !dst->subs || src->kind != dst->kind || src->format != dst->format) RET(3, D3DERR_INVALIDCALL);
  uint32_t faces = src->kind == K_CUBE ? 6 : 1;
  for (uint32_t f = 0; f < faces; f++)
    for (uint32_t sl = 0; sl < src->levels; sl++)
      for (uint32_t dl = 0; dl < dst->levels; dl++) {
        Res *a = &res[src->subs[f * src->levels + sl]], *b = &res[dst->subs[f * dst->levels + dl]];
        if (a->w == b->w && a->h == b->h && a->mem) { memcpy(MEM + res_mem(b), MEM + a->mem, a->size); b->version++; }
      }
  dst->version++;
  RET(3, D3D_OK);
}

// ---- device: bindings ----------------------------------------------------------------------------------------
static void dv_SetTexture(Cpu *c) { if (ARG(1) < 8) st.tex[ARG(1)] = res_index(c, ARG(2), "SetTexture"); RET(3, D3D_OK); }
static void dv_GetTexture(Cpu *c) { give(c, ARG(1) < 8 ? st.tex[ARG(1)] : -1, ARG(2)); RET(3, D3D_OK); }
static void dv_SetStreamSource(Cpu *c) { // (this, stream, buffer, stride)
  if (ARG(1) >= 16) RET(4, D3DERR_INVALIDCALL);
  st.vb[ARG(1)] = res_index(c, ARG(2), "SetStreamSource");
  st.stride[ARG(1)] = ARG(3);
  RET(4, D3D_OK);
}
static void dv_GetStreamSource(Cpu *c) {
  if (ARG(1) >= 16) RET(4, D3DERR_INVALIDCALL);
  give(c, st.vb[ARG(1)], ARG(2));
  w32(ARG(3), st.stride[ARG(1)]);
  RET(4, D3D_OK);
}
static void dv_SetIndices(Cpu *c) { st.ib = res_index(c, ARG(1), "SetIndices"); st.base_index = ARG(2); RET(3, D3D_OK); }
static void dv_GetIndices(Cpu *c) { give(c, st.ib, ARG(1)); w32(ARG(2), st.base_index); RET(3, D3D_OK); }

// ---- device: shaders -----------------------------------------------------------------------------------------
// A shader is kept as the token stream the game supplied. Handles have bit 0 set, which no FVF code has.
static uint32_t *copy_tokens(uint32_t a, uint32_t *n, int is_decl) {
  uint32_t k = 0;
  if (!a) { *n = 0; return 0; }
  if (is_decl) { while (r32(a + 4 * k) != 0xFFFFFFFFu) k++; k++; }
  else {
    k = 1; // version token
    for (;;) {
      uint32_t t = r32(a + 4 * k++);
      if (t == 0x0000FFFFu) break;                        // end
      if ((t & 0xFFFF) == 0xFFFE) k += (t >> 16) & 0x7FFF; // comment: skip its payload
    }
  }
  uint32_t *out = malloc(4 * (size_t)k);
  memcpy(out, MEM + a, 4 * (size_t)k);
  *n = k;
  return out;
}
static void dv_CreateVertexShader(Cpu *c) { // (this, declaration, function or null, handle*, usage)
  vshaders = realloc(vshaders, (size_t)(vshader_n + 1) * sizeof *vshaders);
  Shader *s = &vshaders[vshader_n];
  s->live = 1;
  s->decl = copy_tokens(ARG(1), &s->ndecl, 1);
  s->code = copy_tokens(ARG(2), &s->ncode, 0);
  w32(ARG(3), ((uint32_t)vshader_n++ << 1) | 1);
  RET(5, D3D_OK);
}
static void dv_SetVertexShader(Cpu *c) { st.vshader = ARG(1); RET(2, D3D_OK); } // a handle or an FVF code
static void dv_GetVertexShader(Cpu *c) { w32(ARG(1), st.vshader); RET(2, D3D_OK); }
static void dv_DeleteVertexShader(Cpu *c) {
  uint32_t i = ARG(1) >> 1;
  if ((ARG(1) & 1) && i < (uint32_t)vshader_n && vshaders[i].live) { free(vshaders[i].code); free(vshaders[i].decl); memset(&vshaders[i], 0, sizeof *vshaders); }
  RET(2, D3D_OK);
}
static void dv_SetVertexShaderConstant(Cpu *c) { // (this, register, data, count of 4-float vectors)
  if (ARG(1) + ARG(3) > 256) RET(4, D3DERR_INVALIDCALL);
  memcpy(st.vconst[ARG(1)], P(ARG(2)), 16 * (size_t)ARG(3));
  RET(4, D3D_OK);
}
static void dv_GetVertexShaderConstant(Cpu *c) {
  if (ARG(1) + ARG(3) > 256) RET(4, D3DERR_INVALIDCALL);
  memcpy(P(ARG(2)), st.vconst[ARG(1)], 16 * (size_t)ARG(3));
  RET(4, D3D_OK);
}
static void dv_CreatePixelShader(Cpu *c) { // (this, function, handle*)
  pshaders = realloc(pshaders, (size_t)(pshader_n + 1) * sizeof *pshaders);
  Shader *s = &pshaders[pshader_n];
  memset(s, 0, sizeof *s);
  s->live = 1;
  s->code = copy_tokens(ARG(1), &s->ncode, 0);
  w32(ARG(2), ((uint32_t)pshader_n++ << 1) | 1);
  RET(3, D3D_OK);
}
static void dv_SetPixelShader(Cpu *c) { st.pshader = ARG(1); RET(2, D3D_OK); } // 0: fixed-function texture stages
static void dv_GetPixelShader(Cpu *c) { w32(ARG(1), st.pshader); RET(2, D3D_OK); }
static void dv_DeletePixelShader(Cpu *c) {
  uint32_t i = ARG(1) >> 1;
  if ((ARG(1) & 1) && i < (uint32_t)pshader_n && pshaders[i].live) { free(pshaders[i].code); memset(&pshaders[i], 0, sizeof *pshaders); }
  RET(2, D3D_OK);
}
static void dv_SetPixelShaderConstant(Cpu *c) {
  if (ARG(1) + ARG(3) > 16) RET(4, D3DERR_INVALIDCALL);
  memcpy(st.pconst[ARG(1)], P(ARG(2)), 16 * (size_t)ARG(3));
  RET(4, D3D_OK);
}
static void dv_GetPixelShaderConstant(Cpu *c) {
  if (ARG(1) + ARG(3) > 16) RET(4, D3DERR_INVALIDCALL);
  memcpy(P(ARG(2)), st.pconst[ARG(1)], 16 * (size_t)ARG(3));
  RET(4, D3D_OK);
}

// ---- device: drawing (counted only, for now) ------------------------------------------------------------------
static void count_draw(uint32_t prims) {
  st.draws++; st.prims += prims;
  static uint32_t seen[64][2]; static int nseen;
  for (int i = 0; i < nseen; i++) if (seen[i][0] == st.vshader && seen[i][1] == st.pshader) return;
  if (nseen < 64) { seen[nseen][0] = st.vshader; seen[nseen++][1] = st.pshader; }
  fprintf(stderr, "draw kind: frame %u vertex shader/FVF %x pixel shader %x", d3d8_frame, st.vshader, st.pshader);
  if ((st.vshader & 1) && vshaders[st.vshader >> 1].live) fprintf(stderr, " (decl %u tokens, code %u tokens)", vshaders[st.vshader >> 1].ndecl, vshaders[st.vshader >> 1].ncode);
  fprintf(stderr, "\n");
}
static void dv_DrawPrimitive(Cpu *c) { // (this, type, first vertex, primitives)
  DrawCall d = {DRAW_ARRAYS, ARG(1), ARG(3), ARG(2)};
  count_draw(d.prims);
  gfx_draw(&d);
  RET(4, D3D_OK);
}
static void dv_DrawIndexedPrimitive(Cpu *c) { // (this, type, min index, vertices, first index, primitives)
  DrawCall d = {DRAW_INDEXED, ARG(1), ARG(5), ARG(4), ARG(2), ARG(3)};
  count_draw(d.prims);
  gfx_draw(&d);
  RET(6, D3D_OK);
}
// MP2_DUMP=<frame>: for that frame, write each DrawPrimitiveUP's texture and vertices under out/dump/ (a debugging aid
// until real drawing exists; tools/compose.py puts the pieces together).
static void dump_draw(uint32_t type, uint32_t prims, uint32_t data, uint32_t stride) {
  static int want = -2, n;
  if (want == -2) want = getenv("MP2_DUMP") ? atoi(getenv("MP2_DUMP")) : -1;
  if (want < 0 || d3d8_frame != (uint32_t)want) return;
  char path[200];
  mkdir("out/dump", 0755);
  snprintf(path, sizeof path, "out/dump/draw%03d.txt", n);
  FILE *f = fopen(path, "w");
  uint32_t nv = type == 4 ? prims * 3 : prims + 2;
  Res *t = st.tex[0] >= 0 ? &res[st.tex[0]] : 0, *s = t && t->subs ? &res[t->subs[0]] : 0;
  fprintf(f, "type %u prims %u stride %u fvf %x texture %d format %u size %u %u pitch %u\n", type, prims, stride, st.vshader, st.tex[0],
          s ? s->format : 0, s ? s->w : 0, s ? s->h : 0, s ? s->pitch : 0);
  for (uint32_t i = 0; i < nv; i++) {
    for (uint32_t k = 0; k < stride; k += 4) { float v; memcpy(&v, MEM + data + i * stride + k, 4); fprintf(f, "%g/%08x ", v, r32(data + i * stride + k)); }
    fputc('\n', f);
  }
  fclose(f);
  if (s && s->mem) {
    snprintf(path, sizeof path, "out/dump/draw%03d.raw", n);
    f = fopen(path, "wb");
    fwrite(MEM + s->mem, 1, s->size, f);
    fclose(f);
  }
  n++;
}
static void dv_DrawPrimitiveUP(Cpu *c) { // (this, type, primitives, data, stride)
  DrawCall d = {DRAW_UP, ARG(1), ARG(2), 0, 0, 0, ARG(3), ARG(4)};
  count_draw(d.prims);
  dump_draw(ARG(1), ARG(2), ARG(3), ARG(4));
  gfx_draw(&d);
  RET(5, D3D_OK);
}
static void dv_DrawIndexedPrimitiveUP(Cpu *c) { // (this, type, min index, vertices, primitives, indices, index format, data, stride)
  DrawCall d = {DRAW_INDEXED_UP, ARG(1), ARG(4), 0, ARG(2), ARG(3), ARG(7), ARG(8), ARG(5), ARG(6)};
  count_draw(d.prims);
  gfx_draw(&d);
  RET(9, D3D_OK);
}

// ---- setup ---------------------------------------------------------------------------------------------------
static const char *const surface_methods[11] = {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData",
  "FreePrivateData", "GetContainer", "GetDesc", "LockRect", "UnlockRect"};
static const char *const texture_methods[19] = {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData",
  "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType", "SetLOD", "GetLOD", "GetLevelCount", "GetLevelDesc",
  "GetSurfaceLevel", "LockRect", "UnlockRect", "AddDirtyRect"};
static const char *const cube_methods[19] = {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData",
  "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType", "SetLOD", "GetLOD", "GetLevelCount", "GetLevelDesc",
  "GetCubeMapSurface", "LockRect", "UnlockRect", "AddDirtyRect"};
static const char *const voltex_methods[19] = {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData",
  "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType", "SetLOD", "GetLOD", "GetLevelCount", "GetLevelDesc",
  "GetVolumeLevel", "LockBox", "UnlockBox", "AddDirtyBox"};
static const char *const buffer_methods[14] = {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData",
  "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType", "Lock", "Unlock", "GetDesc"};

void d3d8_res_methods(HostFn *impl) {
  impl[16] = dv_GetBackBuffer; impl[20] = dv_CreateTexture; impl[21] = dv_CreateVolumeTexture; impl[22] = dv_CreateCubeTexture;
  impl[23] = dv_CreateVertexBuffer; impl[24] = dv_CreateIndexBuffer; impl[25] = dv_CreateRenderTarget;
  impl[26] = dv_CreateDepthStencilSurface; impl[27] = dv_CreateImageSurface; impl[28] = dv_CopyRects; impl[29] = dv_UpdateTexture; impl[30] = dv_GetFrontBuffer;
  impl[31] = dv_SetRenderTarget; impl[32] = dv_GetRenderTarget; impl[33] = dv_GetDepthStencilSurface;
  impl[60] = dv_GetTexture; impl[61] = dv_SetTexture;
  impl[70] = dv_DrawPrimitive; impl[71] = dv_DrawIndexedPrimitive; impl[72] = dv_DrawPrimitiveUP; impl[73] = dv_DrawIndexedPrimitiveUP;
  impl[75] = dv_CreateVertexShader; impl[76] = dv_SetVertexShader; impl[77] = dv_GetVertexShader; impl[78] = dv_DeleteVertexShader;
  impl[79] = dv_SetVertexShaderConstant; impl[80] = dv_GetVertexShaderConstant;
  impl[83] = dv_SetStreamSource; impl[84] = dv_GetStreamSource; impl[85] = dv_SetIndices; impl[86] = dv_GetIndices;
  impl[87] = dv_CreatePixelShader; impl[88] = dv_SetPixelShader; impl[89] = dv_GetPixelShader; impl[90] = dv_DeletePixelShader;
  impl[91] = dv_SetPixelShaderConstant; impl[92] = dv_GetPixelShaderConstant;
  if (vt_surface) return;
  static const HostFn common[14] = {r_QueryInterface, r_AddRef, r_Release, r_GetDevice, r_SetPrivateData, r_GetPrivateData, r_FreePrivateData,
                                    r_SetPriority, r_GetPriority, r_PreLoad, r_GetType, r_SetLOD, r_GetLOD, r_GetLevelCount};
  HostFn m[19];
  memcpy(m, common, 7 * sizeof *m);
  m[7] = s_GetContainer; m[8] = s_GetDesc; m[9] = s_LockRect; m[10] = s_UnlockRect;
  vt_surface = com_vtable("IDirect3DSurface8", surface_methods, m, 11);
  memcpy(m, common, sizeof common);
  m[14] = t_GetLevelDesc; m[15] = t_GetSurfaceLevel; m[16] = t_LockRect; m[17] = t_UnlockRect; m[18] = t_AddDirtyRect;
  vt_texture = com_vtable("IDirect3DTexture8", texture_methods, m, 19);
  m[15] = cu_GetCubeMapSurface; m[16] = cu_LockRect; m[17] = cu_UnlockRect; m[18] = cu_AddDirtyRect;
  vt_cube = com_vtable("IDirect3DCubeTexture8", cube_methods, m, 19);
  m[14] = vo_GetLevelDesc; m[15] = 0; m[16] = vo_LockBox; m[17] = vo_UnlockBox; m[18] = vo_AddDirtyBox;
  vt_voltex = com_vtable("IDirect3DVolumeTexture8", voltex_methods, m, 19);
  memcpy(m, common, 11 * sizeof *m);
  m[11] = b_Lock; m[12] = b_Unlock; m[13] = b_GetDesc;
  vt_vb = com_vtable("IDirect3DVertexBuffer8", buffer_methods, m, 14);
  vt_ib = com_vtable("IDirect3DIndexBuffer8", buffer_methods, m, 14);
}

// At device creation and at every Reset: a fresh back buffer and depth buffer of the requested size.
void d3d8_res_reset(uint32_t dev_obj, const uint32_t *pp) {
  if (!device) {
    for (int k = 0; k < 8; k++) st.tex[k] = -1;
    for (int k = 0; k < 16; k++) st.vb[k] = -1;
    st.ib = -1;
  }
  device = dev_obj;
  st.backbuffer = new_surface(pp[0], pp[1], pp[2], 1, 0, -1);
  st.depth = pp[8] ? new_surface(pp[0], pp[1], pp[9], 2, 0, -1) : -1;
  st.rt = st.backbuffer;
  st.ds = st.depth;
}
