// Runtime for the translated game code. Every x86 function becomes `void f_<addr>(Cpu *c)`; all guest state
// (registers, flags, x87 stack) lives in Cpu, and guest memory is one flat 4 GB space at MEM.
#ifndef RT_H
#define RT_H
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct Cpu {
  uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
  uint8_t cf, pf, af, zf, sf, of, df; // each 0 or 1
  uint8_t top;                        // x87 stack top
  uint16_t fcw, fsw;                  // x87 control word; status word holds C0..C3 only
  uint32_t fs_base;                   // the thread's TEB
  uint32_t efl;                       // EFLAGS bits kept only for pushfd/popfd (the ID bit)
  double st[8];
  uint64_t mm[8];                     // MMX registers (kept apart from the x87 stack)
} Cpu;

#include "mmx.h"
void rt_cpuid_mmx(Cpu *c);            // the same CPU with MMX: for modules that cannot work without it
typedef void (*GuestFn)(Cpu *);
typedef struct FnEnt { uint32_t addr; GuestFn fn; } FnEnt;

#ifdef __EMSCRIPTEN__
#define MEM ((uint8_t *)0) // in the browser a guest address is the page's own memory address; host data lives above the guest's space
#else
extern uint8_t *MEM;
#endif

#define HOST_BASE 0xF0000000u // IAT slots of host imports hold HOST_BASE + 4*id

// ---- memory -------------------------------------------------------------------------------------
static inline uint8_t r8(uint32_t a) { return MEM[a]; }
static inline uint16_t r16(uint32_t a) { uint16_t v; memcpy(&v, MEM + a, 2); return v; }
static inline uint32_t r32(uint32_t a) { uint32_t v; memcpy(&v, MEM + a, 4); return v; }
static inline uint64_t r64(uint32_t a) { uint64_t v; memcpy(&v, MEM + a, 8); return v; }
static inline void w8(uint32_t a, uint8_t v) { MEM[a] = v; }
static inline void w16(uint32_t a, uint16_t v) { memcpy(MEM + a, &v, 2); }
static inline void w32(uint32_t a, uint32_t v) { memcpy(MEM + a, &v, 4); }
static inline void w64(uint32_t a, uint64_t v) { memcpy(MEM + a, &v, 8); }
static inline double rf32(uint32_t a) { float v; memcpy(&v, MEM + a, 4); return v; }
static inline double rf64(uint32_t a) { double v; memcpy(&v, MEM + a, 8); return v; }
static inline void wf32(uint32_t a, double d) { float v = (float)d; memcpy(MEM + a, &v, 4); }
static inline void wf64(uint32_t a, double d) { memcpy(MEM + a, &d, 8); }
double rf80(uint32_t a);
void wf80(uint32_t a, double d);

#define PARITY(x) (!(__builtin_popcount((x) & 0xFF) & 1))
#define PUSH32(v) do { c->esp -= 4; w32(c->esp, (v)); } while (0)

// ---- x87 ----------------------------------------------------------------------------------------
#define ST(i) c->st[(c->top + (i)) & 7]
#define FPOP() (c->top = (c->top + 1) & 7)
#define FSW(c) (uint16_t)(((c)->fsw & 0x4700) | ((c)->top << 11))
static inline void fpush(Cpu *c, double v) { c->top = (c->top - 1) & 7; c->st[c->top] = v; }
static inline void fcom(Cpu *c, double a, double b) { // C3=0x4000 C2=0x400 C0=0x100
  c->fsw = (a != a || b != b) ? 0x4500 : a > b ? 0 : a < b ? 0x100 : 0x4000;
}
static inline void fcomi(Cpu *c, double a, double b) {
  int un = (a != a || b != b);
  c->zf = un | (a == b); c->pf = un; c->cf = un | (a < b); c->of = c->sf = c->af = 0;
}
static inline double fround(Cpu *c, double x) {
  switch ((c->fcw >> 10) & 3) {
    case 0: return nearbyint(x); // host stays in round-to-nearest-even
    case 1: return floor(x);
    case 2: return ceil(x);
    default: return trunc(x);
  }
}
static inline uint32_t f2i32(Cpu *c, double x) { x = fround(c, x); return (x >= -2147483648.0 && x < 2147483648.0) ? (uint32_t)(int32_t)x : 0x80000000u; }
static inline uint16_t f2i16(Cpu *c, double x) { x = fround(c, x); return (x >= -32768.0 && x < 32768.0) ? (uint16_t)(int16_t)x : 0x8000; }
static inline uint64_t f2i64(Cpu *c, double x) { x = fround(c, x); return (x >= -9223372036854775808.0 && x < 9223372036854775808.0) ? (uint64_t)(int64_t)x : 0x8000000000000000ull; }
void rt_fxam(Cpu *c);
void rt_fprem(Cpu *c, int ieee);

// ---- control ------------------------------------------------------------------------------------
extern void (*rt_yield)(void);                       // called now and then at Windows calls, so other threads get a turn
void rt_call(Cpu *c, uint32_t addr);                 // indirect call or jump to a guest or host function
void rt_trap(Cpu *c, uint32_t addr, const char *why) __attribute__((noreturn));
void rt_cpuid(Cpu *c);
void rt_rdtsc(Cpu *c);

// ---- provided by the generated code ---------------------------------------------------------------
extern const FnEnt fn_table[];
extern const unsigned fn_count;
extern const char *const host_import_names[];
extern const unsigned host_import_count;
typedef struct SymEnt { const char *module, *name; uint32_t addr; } SymEnt;
extern const SymEnt sym_table[];
extern const unsigned sym_count;
typedef struct ModEnt { const char *name; uint32_t base, size, entry; int is_dll; const char *deps; } ModEnt; // deps: "a.dll,b.dll"
extern const ModEnt mod_table[]; // in dependency order: a DLL comes after the DLLs it imports; the EXE is last
extern const unsigned mod_count;
extern uint32_t rt_host_id;      // id of the host import being called (for generic stubs)

// ---- host side ------------------------------------------------------------------------------------
void rt_init(const char *image_path);
uint32_t rt_sym(const char *module, const char *name);
typedef void (*HostFn)(Cpu *);
void rt_host_register(const char *name, HostFn fn); // name: "kernel32.dll!GetTickCount"
uint32_t rt_guest_call(Cpu *c, uint32_t addr, int nargs, const uint32_t *args); // stdcall or cdecl guest function, from host code
uint32_t rt_host_add(const char *name, HostFn fn);  // a host function the game reaches at run time; returns its guest address
uint32_t rt_host_find(const char *name);            // guest address of a host function, or 0
const char *rt_host_name(uint32_t id);
#endif
