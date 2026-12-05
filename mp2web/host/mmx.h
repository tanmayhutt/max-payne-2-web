// MMX: 64-bit packed integer operations, one small function each. `a` is the destination's old value, `b` the source.
#ifndef MMX_H
#define MMX_H
#include <stdint.h>
#include <string.h>

#define MMX_OP(name, T, N, expr)                                         \
  static inline uint64_t mmx_##name(uint64_t a, uint64_t b) {            \
    T x[N], y[N];                                                        \
    memcpy(x, &a, 8); memcpy(y, &b, 8);                                  \
    for (int i = 0; i < N; i++) { T X = x[i], Y = y[i]; x[i] = (T)(expr); } \
    memcpy(&a, x, 8);                                                    \
    return a;                                                            \
  }
static inline int32_t mmx_clamp(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

MMX_OP(paddb, uint8_t, 8, X + Y)   MMX_OP(paddw, uint16_t, 4, X + Y)   MMX_OP(paddd, uint32_t, 2, X + Y)
MMX_OP(psubb, uint8_t, 8, X - Y)   MMX_OP(psubw, uint16_t, 4, X - Y)   MMX_OP(psubd, uint32_t, 2, X - Y)
MMX_OP(paddsb, int8_t, 8, mmx_clamp(X + Y, -128, 127))     MMX_OP(paddsw, int16_t, 4, mmx_clamp(X + Y, -32768, 32767))
MMX_OP(psubsb, int8_t, 8, mmx_clamp(X - Y, -128, 127))     MMX_OP(psubsw, int16_t, 4, mmx_clamp(X - Y, -32768, 32767))
MMX_OP(paddusb, uint8_t, 8, mmx_clamp(X + Y, 0, 255))      MMX_OP(paddusw, uint16_t, 4, mmx_clamp(X + Y, 0, 65535))
MMX_OP(psubusb, uint8_t, 8, mmx_clamp(X - Y, 0, 255))      MMX_OP(psubusw, uint16_t, 4, mmx_clamp(X - Y, 0, 65535))
MMX_OP(pmullw, int16_t, 4, (int32_t)X * Y)                 MMX_OP(pmulhw, int16_t, 4, ((int32_t)X * Y) >> 16)
MMX_OP(pcmpeqb, uint8_t, 8, X == Y ? 0xFF : 0)   MMX_OP(pcmpeqw, uint16_t, 4, X == Y ? 0xFFFF : 0)   MMX_OP(pcmpeqd, uint32_t, 2, X == Y ? 0xFFFFFFFFu : 0)
MMX_OP(pcmpgtb, int8_t, 8, X > Y ? -1 : 0)       MMX_OP(pcmpgtw, int16_t, 4, X > Y ? -1 : 0)         MMX_OP(pcmpgtd, int32_t, 2, X > Y ? -1 : 0)

static inline uint64_t mmx_paddq(uint64_t a, uint64_t b) { return a + b; }
static inline uint64_t mmx_psubq(uint64_t a, uint64_t b) { return a - b; }
static inline uint64_t mmx_pand(uint64_t a, uint64_t b) { return a & b; }
static inline uint64_t mmx_pandn(uint64_t a, uint64_t b) { return ~a & b; }
static inline uint64_t mmx_por(uint64_t a, uint64_t b) { return a | b; }
static inline uint64_t mmx_pxor(uint64_t a, uint64_t b) { return a ^ b; }
static inline uint64_t mmx_pmaddwd(uint64_t a, uint64_t b) {
  int16_t x[4], y[4];
  int32_t r[2];
  memcpy(x, &a, 8); memcpy(y, &b, 8);
  r[0] = (int32_t)((uint32_t)(x[0] * y[0]) + (uint32_t)(x[1] * y[1]));
  r[1] = (int32_t)((uint32_t)(x[2] * y[2]) + (uint32_t)(x[3] * y[3]));
  memcpy(&a, r, 8);
  return a;
}

// Shifts: the count is a whole 64-bit value; a count past the lane width clears (or sign-fills) every lane.
#define MMX_SHIFT(name, T, N, BITS, over, expr)                          \
  static inline uint64_t mmx_##name(uint64_t a, uint64_t n) {            \
    T x[N];                                                              \
    memcpy(x, &a, 8);                                                    \
    for (int i = 0; i < N; i++) { T X = x[i]; x[i] = (T)(n >= BITS ? (over) : (expr)); } \
    memcpy(&a, x, 8);                                                    \
    return a;                                                            \
  }
MMX_SHIFT(psllw, uint16_t, 4, 16, 0, X << n)   MMX_SHIFT(pslld, uint32_t, 2, 32, 0, X << n)   MMX_SHIFT(psllq, uint64_t, 1, 64, 0, X << n)
MMX_SHIFT(psrlw, uint16_t, 4, 16, 0, X >> n)   MMX_SHIFT(psrld, uint32_t, 2, 32, 0, X >> n)   MMX_SHIFT(psrlq, uint64_t, 1, 64, 0, X >> n)
MMX_SHIFT(psraw, int16_t, 4, 16, X < 0 ? -1 : 0, X >> n)   MMX_SHIFT(psrad, int32_t, 2, 32, X < 0 ? -1 : 0, X >> n)

// Packs: destination lanes fill the low half, source lanes the high half.
static inline uint64_t mmx_packsswb(uint64_t a, uint64_t b) {
  int16_t x[8]; int8_t r[8];
  memcpy(x, &a, 8); memcpy(x + 4, &b, 8);
  for (int i = 0; i < 8; i++) r[i] = (int8_t)mmx_clamp(x[i], -128, 127);
  memcpy(&a, r, 8);
  return a;
}
static inline uint64_t mmx_packuswb(uint64_t a, uint64_t b) {
  int16_t x[8]; uint8_t r[8];
  memcpy(x, &a, 8); memcpy(x + 4, &b, 8);
  for (int i = 0; i < 8; i++) r[i] = (uint8_t)mmx_clamp(x[i], 0, 255);
  memcpy(&a, r, 8);
  return a;
}
static inline uint64_t mmx_packssdw(uint64_t a, uint64_t b) {
  int32_t x[4]; int16_t r[4];
  memcpy(x, &a, 8); memcpy(x + 2, &b, 8);
  for (int i = 0; i < 4; i++) r[i] = (int16_t)mmx_clamp(x[i], -32768, 32767);
  memcpy(&a, r, 8);
  return a;
}
// Unpacks: interleave the low (or high) halves, destination lane first.
#define MMX_UNPACK(name, T, N, FROM)                                     \
  static inline uint64_t mmx_##name(uint64_t a, uint64_t b) {            \
    T x[N], y[N], r[N];                                                  \
    memcpy(x, &a, 8); memcpy(y, &b, 8);                                  \
    for (int i = 0; i < N / 2; i++) { r[2 * i] = x[FROM + i]; r[2 * i + 1] = y[FROM + i]; } \
    memcpy(&a, r, 8);                                                    \
    return a;                                                            \
  }
MMX_UNPACK(punpcklbw, uint8_t, 8, 0)   MMX_UNPACK(punpcklwd, uint16_t, 4, 0)   MMX_UNPACK(punpckldq, uint32_t, 2, 0)
MMX_UNPACK(punpckhbw, uint8_t, 8, 4)   MMX_UNPACK(punpckhwd, uint16_t, 4, 2)   MMX_UNPACK(punpckhdq, uint32_t, 2, 1)
#endif
