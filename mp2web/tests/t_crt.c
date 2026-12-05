// Runs functions of the game's own C runtime (msvcr71.dll), translated from x86, and checks their results
// against this machine's C library.
#include "rt.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CRT "msvcr71.dll"
#define STACK_TOP 0x2FF00000u
#define SCRATCH 0x30000000u
#define TEB 0x7FFD0000u

static Cpu cpu;
static int passed, failed;
static uint32_t heap = SCRATCH;

static uint32_t galloc(uint32_t n) { uint32_t p = heap; heap += (n + 15) & ~15u; return p; }
static uint32_t gstr(const char *s) { uint32_t p = galloc((uint32_t)strlen(s) + 1); strcpy((char *)MEM + p, s); return p; }
static char *H(uint32_t p) { return (char *)MEM + p; }

// Calls a guest function with 32-bit arguments; works for cdecl and stdcall. Returns eax.
static uint32_t gcall(uint32_t addr, int n, ...) {
  uint32_t args[16];
  va_list ap;
  va_start(ap, n);
  for (int i = 0; i < n; i++) args[i] = va_arg(ap, uint32_t);
  va_end(ap);
  uint32_t sp0 = cpu.esp;
  for (int i = n - 1; i >= 0; i--) { cpu.esp -= 4; w32(cpu.esp, args[i]); }
  cpu.esp -= 4;
  w32(cpu.esp, 0xDEADBEEF);
  rt_call(&cpu, addr);
  if (cpu.esp != sp0 && cpu.esp != sp0 - 4 * (uint32_t)n) {
    fprintf(stderr, "stack imbalance after call to %08x: esp=%08x expected %08x\n", addr, cpu.esp, sp0);
    exit(4);
  }
  cpu.esp = sp0;
  return cpu.eax;
}
static const char *last_fn = "";
static uint32_t F(const char *name) { last_fn = name; return rt_sym(CRT, name); }
static double fret(void) { double v = cpu.st[cpu.top]; cpu.top = (cpu.top + 1) & 7; return v; }
static double call_d1(const char *name, double x) {
  uint64_t b; memcpy(&b, &x, 8);
  gcall(F(name), 2, (uint32_t)b, (uint32_t)(b >> 32));
  return fret();
}
static double call_d2(const char *name, double x, double y) {
  uint64_t a, b; memcpy(&a, &x, 8); memcpy(&b, &y, 8);
  gcall(F(name), 4, (uint32_t)a, (uint32_t)(a >> 32), (uint32_t)b, (uint32_t)(b >> 32));
  return fret();
}

// The few Windows calls these library functions make (per-thread data for errno). stdcall: the callee pops.
static uint32_t ptd;
static void h_GetLastError(Cpu *c) { fprintf(stderr, "(GetLastError reached from %s)\n", last_fn); c->eax = 0; c->esp += 4; }
static void h_SetLastError(Cpu *c) { c->esp += 8; }
static void h_TlsGetValue(Cpu *c) { c->eax = ptd; c->esp += 8; }

static void check(const char *what, int ok) {
  if (ok) passed++; else { failed++; printf("FAIL %s\n", what); }
}
static void check_d(const char *what, double got, double want) {
  double tol = 1e-12 * (fabs(want) > 1 ? fabs(want) : 1);
  if (fabs(got - want) <= tol) passed++; else { failed++; printf("FAIL %s: got %.17g want %.17g\n", what, got, want); }
}
static int sgn(int x) { return (x > 0) - (x < 0); }

int main(int argc, char **argv) {
  rt_init(argc > 1 ? argv[1] : "out/crt/image.bin");
  cpu.esp = STACK_TOP;
  cpu.fcw = 0x27F; // what the Windows CRT sets: 53-bit precision, round to nearest
  cpu.fs_base = TEB;
  w32(TEB, 0xFFFFFFFF);
  w32(TEB + 0x18, TEB);
  ptd = galloc(1024);
  rt_host_register("kernel32.dll!GetLastError", h_GetLastError);
  rt_host_register("kernel32.dll!SetLastError", h_SetLastError);
  rt_host_register("kernel32.dll!TlsGetValue", h_TlsGetValue);

  // ---- strings and memory
  const char *words[] = {"", "a", "payne", "The Fall of Max Payne", "noir york city, a late goodbye", "0123456789abcdef0123456789abcdef!"};
  for (int i = 0; i < 6; i++) {
    uint32_t s = gstr(words[i]);
    check("strlen", gcall(F("strlen"), 1, s) == strlen(words[i]));
    uint32_t d = galloc(128);
    check("strcpy ret", gcall(F("strcpy"), 2, d, s) == d);
    check("strcpy", !strcmp(H(d), words[i]));
    gcall(F("strcat"), 2, d, gstr("+tail"));
    char want[128]; strcpy(want, words[i]); strcat(want, "+tail");
    check("strcat", !strcmp(H(d), want));
    for (int j = 0; j < 6; j++) {
      uint32_t t = gstr(words[j]);
      check("strcmp", sgn((int)gcall(F("strcmp"), 2, s, t)) == sgn(strcmp(words[i], words[j])));
      check("strncmp", sgn((int)gcall(F("strncmp"), 3, s, t, 4)) == sgn(strncmp(words[i], words[j], 4)));
      const char *hs = strstr(words[i], words[j]);
      uint32_t g = gcall(F("strstr"), 2, s, t);
      check("strstr", hs ? g == s + (uint32_t)(hs - words[i]) : g == 0);
    }
    const char *hc = strchr(words[i], 'a'), *hr = strrchr(words[i], 'a');
    uint32_t g = gcall(F("strchr"), 2, s, 'a');
    check("strchr", hc ? g == s + (uint32_t)(hc - words[i]) : g == 0);
    g = gcall(F("strrchr"), 2, s, 'a');
    check("strrchr", hr ? g == s + (uint32_t)(hr - words[i]) : g == 0);
  }
  for (int len = 0; len < 70; len += 3) {
    for (int off = 0; off < 4; off++) {
      uint32_t a = galloc(256), b = galloc(256);
      uint8_t ref[256];
      for (int i = 0; i < 256; i++) { MEM[a + i] = (uint8_t)(i * 7 + len); MEM[b + i] = 0xEE; }
      memset(ref, 0xEE, 256);
      memcpy(ref + 8 + off, MEM + a + off, (size_t)len);
      gcall(F("memcpy"), 3, b + 8 + off, a + off, (uint32_t)len);
      check("memcpy", !memcmp(MEM + b, ref, 256));
      memcpy(ref, MEM + a, 256);
      memmove(ref + 5 + off, ref + off, (size_t)len); // overlapping, forward
      gcall(F("memmove"), 3, a + 5 + off, a + off, (uint32_t)len);
      check("memmove", !memcmp(MEM + a, ref, 256));
      memset(ref + 3, 0x5A, (size_t)len);
      gcall(F("memset"), 3, a + 3, 0x5A, (uint32_t)len);
      check("memset", !memcmp(MEM + a, ref, 256));
      check("memcmp", sgn((int)gcall(F("memcmp"), 3, a, b, (uint32_t)len + 1)) == sgn(memcmp(MEM + a, MEM + b, (size_t)len + 1)));
    }
  }

  // ---- 64-bit integers: _i64toa and _atoi64 run the compiler's 64-bit multiply/divide helpers (adc/sbb/mul/div chains)
  uint64_t xs[] = {0, 1, 7, 0xFFFFFFFFull, 0x100000000ull, 0x123456789ABCDEFull, 0x8000000000000001ull, 0xFFFFFFFFFFFFFFFFull, 1000000007ull, 0xFEDCBA9876543210ull};
  for (int i = 0; i < 10; i++) {
    uint64_t a = xs[i];
    uint32_t buf = galloc(96);
    char want[96];
    gcall(F("_i64toa"), 4, (uint32_t)a, (uint32_t)(a >> 32), buf, 10);
    snprintf(want, sizeof want, "%lld", (long long)a);
    check("_i64toa", !strcmp(H(buf), want));
    gcall(F("_ui64toa"), 4, (uint32_t)a, (uint32_t)(a >> 32), buf, 16);
    snprintf(want, sizeof want, "%llx", (unsigned long long)a);
    check("_ui64toa", !strcmp(H(buf), want));
  }

  // ---- qsort with a guest comparator: indirect calls from translated code into translated code
  {
    const char *names[] = {"mona", "max", "vlad", "winterson", "bravura", "kaufman", "mike", "vinnie", "alex", "corcoran", "woden", "annie"};
    uint32_t arr = galloc(12 * 16);
    char ref[12][16];
    for (int i = 0; i < 12; i++) { memset(H(arr + 16 * i), 0, 16); strcpy(H(arr + 16 * i), names[i]); memset(ref[i], 0, 16); strcpy(ref[i], names[i]); }
    qsort(ref, 12, 16, (int (*)(const void *, const void *))strcmp);
    gcall(F("qsort"), 4, arr, 12, 16, F("strcmp"));
    check("qsort", !memcmp(H(arr), ref, sizeof ref));
  }

  // ---- floating point: x87 code paths
  double vs[] = {0.0, 0.5, 1.0, 2.0, 3.75, 10.0, 123.456, 1e-5, 7e8, -0.5, -2.25, -99.9};
  for (int i = 0; i < 12; i++) {
    double x = vs[i];
    if (x >= 0) check_d("sqrt", call_d1("sqrt", x), sqrt(x));
    check_d("sin", call_d1("sin", x), sin(x));
    check_d("cos", call_d1("cos", x), cos(x));
    check_d("tan", call_d1("tan", x), tan(x));
    check_d("atan", call_d1("atan", x), atan(x));
    check_d("floor", call_d1("floor", x), floor(x));
    check_d("ceil", call_d1("ceil", x), ceil(x));
    check_d("fabs", call_d1("fabs", x), fabs(x));
    if (fabs(x) < 700) check_d("exp", call_d1("exp", x), exp(x));
    if (x > 0) check_d("log", call_d1("log", x), log(x));
    if (x > 0) check_d("log10", call_d1("log10", x), log10(x));
    for (int j = 0; j < 12; j++) {
      double y = vs[j];
      check_d("atan2", call_d2("atan2", x, y), atan2(x, y));
      if (y != 0) check_d("fmod", call_d2("fmod", x, y), fmod(x, y));
      if (x > 0 && fabs(y) < 20) check_d("pow", call_d2("pow", x, y), pow(x, y));
    }
    // _ftol: the float-to-int conversion every C cast in the game goes through (takes ST0, returns edx:eax)
    cpu.top = (cpu.top - 1) & 7;
    cpu.st[cpu.top] = x;
    gcall(F("_ftol"), 0);
    check("_ftol", (int64_t)(((uint64_t)cpu.edx << 32) | cpu.eax) == (int64_t)x);
  }

  // ---- number formatting and parsing (larger functions, tables, locale data)
  int ns[] = {0, 1, -1, 42, 2003, -2147483647, 2147483647, 65536};
  for (int i = 0; i < 8; i++) {
    uint32_t buf = galloc(64);
    char want[64];
    gcall(F("_itoa"), 3, (uint32_t)ns[i], buf, 10);
    snprintf(want, sizeof want, "%d", ns[i]);
    check("_itoa 10", !strcmp(H(buf), want));
    gcall(F("_itoa"), 3, (uint32_t)ns[i], buf, 16);
    snprintf(want, sizeof want, "%x", (unsigned)ns[i]);
    check("_itoa 16", !strcmp(H(buf), want));
    // atoi/_atoi64 need the library's own startup (per-thread locale data) to have run: that comes with the Windows layer.
  }

  printf("%d passed, %d failed\n", passed, failed);
  return failed != 0;
}
