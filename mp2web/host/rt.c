#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#ifndef __EMSCRIPTEN__
#include <sys/mman.h>
uint8_t *MEM;
#endif
uint32_t rt_host_id;
int rt_trace;

// ---- function lookup: open-addressing hash from guest address to translated function ------------------
static uint32_t *h_addr;
static GuestFn *h_fn;
static uint32_t h_mask;
static HostFn *host_fns;

static inline uint32_t hash32(uint32_t a) { a *= 0x9E3779B1u; return a ^ (a >> 15); }

static void build_hash(void) {
  uint32_t n = 1;
  while (n < fn_count * 2 + 16) n <<= 1;
  h_mask = n - 1;
  h_addr = calloc(n, sizeof *h_addr);
  h_fn = calloc(n, sizeof *h_fn);
  for (unsigned i = 0; i < fn_count; i++) {
    uint32_t h = hash32(fn_table[i].addr) & h_mask;
    while (h_fn[h]) h = (h + 1) & h_mask;
    h_addr[h] = fn_table[i].addr;
    h_fn[h] = fn_table[i].fn;
  }
}

void rt_trap(Cpu *c, uint32_t addr, const char *why) {
  fprintf(stderr, "TRAP at %08x: %s (eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x)\n", addr, why,
          c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
  fprintf(stderr, "  stack:");
  for (int i = 0; i < 8; i++) fprintf(stderr, " %08x", r32(c->esp + 4 * (uint32_t)i));
  // Likely return addresses on the stack: values that point just past a call instruction inside a module.
  fprintf(stderr, "\n  callers (stack scan):");
  int shown = 0;
  for (uint32_t sp = c->esp; sp < 0x2FF00000u && sp < c->esp + 0x4000 && shown < 24; sp += 4) {
    uint32_t v = r32(sp);
    int in_mod = 0;
    for (unsigned i = 0; i < mod_count; i++) if (v >= mod_table[i].base + 0x1000 && v < mod_table[i].base + mod_table[i].size) in_mod = 1;
    if (!in_mod) continue;
    if (r8(v - 5) == 0xE8 || (r8(v - 6) == 0xFF && r8(v - 5) == 0x15) || (r8(v - 2) == 0xFF && (r8(v - 1) & 0xF8) == 0xD0) ||
        (r8(v - 3) == 0xFF && (r8(v - 2) & 0xF8) == 0x50) || (r8(v - 6) == 0xFF && (r8(v - 5) & 0xF8) == 0x90)) {
      fprintf(stderr, " %08x", v);
      shown++;
    }
  }
  fprintf(stderr, "\n");
  exit(3);
}

// Host functions the game does not import by name but reaches at run time (GetProcAddress, COM methods).
#define MAX_EXTRA 4096
static const char *extra_names[MAX_EXTRA];
static HostFn extra_fns[MAX_EXTRA];
static unsigned extra_n;

uint32_t rt_host_add(const char *name, HostFn fn) {
  if (extra_n == MAX_EXTRA) { fprintf(stderr, "too many extra host functions\n"); exit(2); }
  extra_names[extra_n] = name;
  extra_fns[extra_n] = fn;
  return HOST_BASE + 4 * (host_import_count + extra_n++);
}
const char *rt_host_name(uint32_t id) {
  if (id < host_import_count) return host_import_names[id];
  return id - host_import_count < extra_n ? extra_names[id - host_import_count] : "?";
}
uint32_t rt_host_find(const char *name) { // guest address of a host function, or 0
  for (unsigned i = 0; i < host_import_count; i++)
    if (!strcmp(host_import_names[i], name)) return HOST_BASE + 4 * i;
  for (unsigned i = 0; i < extra_n; i++)
    if (!strcmp(extra_names[i], name)) return HOST_BASE + 4 * (host_import_count + i);
  return 0;
}

// MP2_WATCH=<hex address>: report every indirect call from that return address, with any text the registers or arguments point at.
static uint32_t watch_ret, watch_target; // MP2_WATCH_TARGET=<hex address>: the same, by called function
static void watch_text(const char *what, uint32_t v) {
  for (int pass = 0; pass < 2; pass++) { // the value itself, then a std::string at that address
    uint32_t a = v;
    if (pass) { if (v < 0x10000 || v >= 0xF0000000u || r32(v + 20) > 4096) return; a = r32(v + 24) >= 16 ? r32(v + 4) : v + 4; }
    if (a < 0x10000 || a >= 0xF0000000u) continue;
    int n = 0;
    for (const unsigned char *q = MEM + a; *q && n < 200; q++, n++) if (*q < 32 || *q > 126) { n = -1; break; }
    if (n >= 3) fprintf(stderr, "    %s%s -> \"%s\"\n", what, pass ? " (string object)" : "", (const char *)MEM + a);
  }
}
static void watch_report(Cpu *c, uint32_t addr) {
  static const char *const names[] = {"eax", "ecx", "edx", "ebx", "ebp", "esi", "edi"};
  uint32_t regs[] = {c->eax, c->ecx, c->edx, c->ebx, c->ebp, c->esi, c->edi};
  fprintf(stderr, "WATCH call to %08x from %08x: args %x %x %x %x\n", addr, r32(c->esp), r32(c->esp + 4), r32(c->esp + 8), r32(c->esp + 12), r32(c->esp + 16));
  fprintf(stderr, "WATCH call to %08x: eax=%08x ecx=%08x edx=%08x ebx=%08x ebp=%08x esi=%08x edi=%08x\n", addr, c->eax, c->ecx, c->edx, c->ebx, c->ebp, c->esi, c->edi);
  for (int i = 0; i < 7; i++) {
    watch_text(names[i], regs[i]);
    for (uint32_t o = 0; o <= 0x100 && regs[i] >= 0x10000 && regs[i] < 0xF0000000u; o += 4) {
      char w[32];
      snprintf(w, sizeof w, "%s+0x%x", names[i], o);
      watch_text(w, r32(regs[i] + o));
    }
  }
  for (uint32_t i = 1; i <= 6; i++) { char w[32]; snprintf(w, sizeof w, "arg%u", i - 1); watch_text(w, r32(c->esp + 4 * i)); }
}
void (*rt_yield)(void);
void rt_call(Cpu *c, uint32_t addr) {
  { // MP2_CALLS=<lo>-<hi> (hex): one line for every indirect or cross-module call into that address range
    static uint32_t lo, hi, flo, fhi = 0xFFFFFFFFu; static int got; // MP2_CALLS_FROM=<lo>-<hi>: only callers in that range
    if (!got) { got = 1; const char *e = getenv("MP2_CALLS"); if (e) sscanf(e, "%x-%x", &lo, &hi); e = getenv("MP2_CALLS_FROM"); if (e) sscanf(e, "%x-%x", &flo, &fhi); }
    if (hi && addr >= lo && addr < hi && r32(c->esp) >= flo && r32(c->esp) < fhi) {
      fprintf(stderr, "CALL %08x from %08x ecx=%08x edx=%08x args %x %x |", addr, r32(c->esp), c->ecx, c->edx, r32(c->esp + 4), r32(c->esp + 8));
      if (c->ecx >= 0x10000 && c->ecx < 0xF0000000u) for (int i = 0; i < 16; i++) fprintf(stderr, " %08x", r32(c->ecx + 4 * i));
      fprintf(stderr, "\n");
    }
  }
  if ((watch_ret && r32(c->esp) == watch_ret) || (watch_target && addr == watch_target)) watch_report(c, addr);
  if (addr >= HOST_BASE) {
    static unsigned calls;
    static int listed; // MP2_MISSING=1: list the imports the host does not provide
    if (!listed && (listed = 1) && getenv("MP2_MISSING"))
      for (unsigned i = 0; i < host_import_count; i++) if (!host_fns[i]) fprintf(stderr, "missing: %s\n", host_import_names[i]);
    if (rt_yield && !(++calls & 63)) rt_yield();
    uint32_t id = (addr - HOST_BASE) / 4;
    if (id >= host_import_count && id - host_import_count < extra_n) {
      rt_host_id = id;
      if (rt_trace) fprintf(stderr, "%s(%x, %x, %x, %x) from %08x\n", extra_names[id - host_import_count], r32(c->esp + 4), r32(c->esp + 8), r32(c->esp + 12), r32(c->esp + 16), r32(c->esp));
      extra_fns[id - host_import_count](c);
      if (rt_trace) fprintf(stderr, "  = %x\n", c->eax);
      return;
    }
    if (id < host_import_count && host_fns[id]) {
      rt_host_id = id;
      static int tid = -1; if (tid < 0) tid = getenv("MP2_TRACE_THREAD") ? atoi(getenv("MP2_TRACE_THREAD")) : 0; // one thread's Windows calls only
      if (rt_trace || (tid && r32(c->fs_base + 0x24) == (uint32_t)tid)) fprintf(stderr, "%s(%x, %x, %x, %x) from %08x\n", host_import_names[id], r32(c->esp + 4), r32(c->esp + 8), r32(c->esp + 12), r32(c->esp + 16), r32(c->esp));
      host_fns[id](c);
      if (rt_trace) fprintf(stderr, "  = %x\n", c->eax);
      return;
    }
    char msg[256];
    snprintf(msg, sizeof msg, "host import not implemented: %s", id < host_import_count ? host_import_names[id] : "?");
    rt_trap(c, addr, msg);
  }
  uint32_t h = hash32(addr) & h_mask;
  while (h_fn[h]) {
    if (h_addr[h] == addr) { h_fn[h](c); return; }
    h = (h + 1) & h_mask;
  }
  rt_trap(c, addr, "indirect call to an address that was not translated");
}

uint32_t rt_guest_call(Cpu *c, uint32_t addr, int nargs, const uint32_t *args) {
  uint32_t sp0 = c->esp;
  for (int i = nargs - 1; i >= 0; i--) { c->esp -= 4; w32(c->esp, args[i]); }
  c->esp -= 4;
  w32(c->esp, 0xDEADBEEF);
  rt_call(c, addr);
  if (c->esp != sp0 && c->esp != sp0 - 4 * (uint32_t)nargs) {
    char msg[100];
    snprintf(msg, sizeof msg, "stack imbalance after guest call: esp=%08x expected %08x", c->esp, sp0);
    rt_trap(c, addr, msg);
  }
  c->esp = sp0;
  return c->eax;
}

void rt_host_register(const char *name, HostFn fn) {
  for (unsigned i = 0; i < host_import_count; i++)
    if (!strcmp(host_import_names[i], name)) { host_fns[i] = fn; return; }
}

uint32_t rt_sym(const char *module, const char *name) {
  for (unsigned i = 0; i < sym_count; i++)
    if (!strcmp(sym_table[i].name, name) && !strcmp(sym_table[i].module, module)) return sym_table[i].addr;
  fprintf(stderr, "symbol not found: %s!%s\n", module, name);
  exit(2);
}

void rt_init(const char *image_path) {
  if (getenv("MP2_WATCH_TARGET")) watch_target = (uint32_t)strtoul(getenv("MP2_WATCH_TARGET"), 0, 16);
  if (getenv("MP2_WATCH")) watch_ret = (uint32_t)strtoul(getenv("MP2_WATCH"), 0, 16);
#ifndef __EMSCRIPTEN__
  MEM = mmap(0, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (MEM == MAP_FAILED) { perror("mmap"); exit(2); }
#endif
  FILE *f = fopen(image_path, "rb");
  if (!f) { perror(image_path); exit(2); }
  uint32_t n;
  if (fread(&n, 4, 1, f) != 1) exit(2);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t hdr[2];
    if (fread(hdr, 4, 2, f) != 2 || fread(MEM + hdr[0], 1, hdr[1], f) != hdr[1]) { fprintf(stderr, "bad image\n"); exit(2); }
  }
  fclose(f);
  host_fns = calloc(host_import_count + 1, sizeof *host_fns);
  build_hash();
}

// ---- x87 helpers ----------------------------------------------------------------------------------
double rf80(uint32_t a) {
  uint64_t m = r64(a);
  uint16_t se = r16(a + 8);
  int e = se & 0x7FFF;
  double v;
  if (e == 0 && m == 0) v = 0.0;
  else if (e == 0x7FFF) v = (m << 1) ? NAN : INFINITY;
  else v = ldexp((double)m, e - 16383 - 63);
  return (se & 0x8000) ? -v : v;
}

void wf80(uint32_t a, double d) {
  uint16_t se = signbit(d) ? 0x8000 : 0;
  uint64_t m = 0;
  if (d != d) { se |= 0x7FFF; m = 0xC000000000000000ull; }
  else if (isinf(d)) { se |= 0x7FFF; m = 0x8000000000000000ull; }
  else if (d != 0.0) {
    int e;
    double fr = frexp(fabs(d), &e); // fr in [0.5, 1)
    m = (uint64_t)ldexp(fr, 64);
    se |= (uint16_t)(e - 1 + 16383);
  }
  w64(a, m);
  w16(a + 8, se);
}

void rt_fxam(Cpu *c) {
  double x = ST(0);
  uint16_t f;
  if (x != x) f = 0x100;                // NaN: C0
  else if (isinf(x)) f = 0x500;         // C2 C0
  else if (x == 0.0) f = 0x4000;        // C3
  else f = 0x400;                       // normal: C2
  if (signbit(x)) f |= 0x200;           // C1 = sign
  c->fsw = f;
}

void rt_fprem(Cpu *c, int ieee) {
  double a = ST(0), b = ST(1);
  double r = ieee ? remainder(a, b) : fmod(a, b);
  int64_t q = (int64_t)(ieee ? nearbyint((a - r) / b) : trunc(a / b));
  if (q < 0) q = -q;
  ST(0) = r;
  c->fsw = (uint16_t)(((q & 4) ? 0x100 : 0) | ((q & 2) ? 0x4000 : 0) | ((q & 1) ? 0x200 : 0)); // C2 = 0: reduction complete
}

void rt_cpuid(Cpu *c) { // a plain Pentium II-class CPU: FPU, TSC, CMOV; no MMX or SSE, so the game's x87 paths run
  if (c->eax == 0) { c->eax = 1; c->ebx = 0x756E6547; c->edx = 0x49656E69; c->ecx = 0x6C65746E; }
  else { c->eax = 0x652; c->ebx = 0; c->ecx = 0; c->edx = 0x00008111; }
}

void rt_cpuid_mmx(Cpu *c) {
  uint32_t leaf = c->eax;
  rt_cpuid(c);
  if (leaf) c->edx |= 0x00800000;
}

void rt_rdtsc(Cpu *c) {
  static uint64_t t;
  t += 100000;
  c->eax = (uint32_t)t;
  c->edx = (uint32_t)(t >> 32);
}
