// The Windows the game sees. Each function here replaces one import of KERNEL32, USER32, ... and follows
// stdcall: arguments on the guest stack, result in eax, and the callee pops the return address and arguments.
#include "win32.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define HEAP_LO 0x40000000u
#define HEAP_HI 0xA0000000u
#define VA_LO 0xA0000000u
#ifdef __EMSCRIPTEN__
#define VA_HI 0xC0000000u // the host's own data starts here (GLOBAL_BASE in tools/build_web.py)
#else
#define VA_HI 0xE0000000u
#endif
#define FAKE_HEAP 0x00110000u
#define EXE_DIR "C:\\MP2\\"

uint32_t last_error;
static uint32_t tls[1088];
static uint8_t tls_used[1088];
static uint32_t cmdline, env_a, env_w;

// ---- guest heap: power-of-two size classes with free lists, 8-byte header (size, class) ---------------
static uint32_t heap_top = HEAP_LO, va_top = VA_LO;
static uint32_t free_list[32];

uint32_t g_alloc(uint32_t n, int zero) {
  uint32_t k = 4;
  while ((1u << k) < n + 8) k++;
  uint32_t p = free_list[k];
  if (p) {
    free_list[k] = r32(p);
    if (zero) memset(MEM + p, 0, n);
  } else {
    if (heap_top + (1ull << k) > HEAP_HI) { fprintf(stderr, "guest heap exhausted\n"); exit(2); }
    p = heap_top + 8;
    heap_top += 1u << k; // fresh pages are zero
  }
  w32(p - 8, n);
  w32(p - 4, k);
  return p;
}
void g_free(uint32_t p) {
  if (!p) return;
  uint32_t k = r32(p - 4);
  if (k < 4 || k > 31) { fprintf(stderr, "free of a bad block %08x\n", p); return; }
  w32(p - 4, 0);
  w32(p, free_list[k]);
  free_list[k] = p;
  // remember the class for a later reuse: g_alloc rewrites the header
  (void)k;
}
uint32_t g_size(uint32_t p) { return r32(p - 8); }
uint32_t g_realloc(uint32_t p, uint32_t n, int zero) {
  if (!p) return g_alloc(n, zero);
  uint32_t old = g_size(p), k = r32(p - 4);
  if (n + 8 <= (1u << k)) {
    if (zero && n > old) memset(MEM + p + old, 0, n - old);
    w32(p - 8, n);
    return p;
  }
  uint32_t q = g_alloc(n, zero);
  memcpy(MEM + q, MEM + p, old);
  g_free(p);
  return q;
}
uint32_t g_strdup(const char *s) {
  uint32_t p = g_alloc((uint32_t)strlen(s) + 1, 0);
  strcpy(P(p), s);
  return p;
}

// ---- modules ----------------------------------------------------------------------------------------
static const ModEnt *mod_by_name(const char *name) {
  const char *b = strrchr(name, '\\');
  b = b ? b + 1 : name;
  for (unsigned i = 0; i < mod_count; i++) {
    size_t n = strlen(mod_table[i].name);
    if (!strcasecmp(mod_table[i].name, b)) return &mod_table[i];
    if (strlen(b) + 4 == n && !strncasecmp(mod_table[i].name, b, n - 4)) return &mod_table[i]; // name without ".dll"
  }
  return 0;
}
static const ModEnt *mod_by_base(uint32_t base) {
  for (unsigned i = 0; i < mod_count; i++)
    if (mod_table[i].base == base) return &mod_table[i];
  return 0;
}
static const ModEnt *exe(void) { return &mod_table[mod_count - 1]; }

// Windows' own DLLs get a fake handle; GetProcAddress on one finds the host function of that name, if the game imports it.
static const char *const sysmods[] = {"kernel32", "user32", "gdi32", "advapi32", "ole32", "oleaut32", "shell32", "shlwapi", "winmm", "dsound", "dinput", "wsock32", "d3d8", "d3d9"};
#define SYSMOD_BASE 0x7C000000u
static uint32_t sysmod_handle(const char *name) {
  const char *b = strrchr(name, '\\');
  b = b ? b + 1 : name;
  for (unsigned i = 0; i < sizeof sysmods / sizeof *sysmods; i++) {
    size_t n = strlen(sysmods[i]);
    if (!strncasecmp(b, sysmods[i], n) && (!b[n] || !strcasecmp(b + n, ".dll"))) return SYSMOD_BASE + (i << 16);
  }
  return 0;
}
static uint32_t module_handle(const char *name) {
  const ModEnt *m = mod_by_name(name);
  return m ? m->base : sysmod_handle(name);
}
// Runs a module's entry point once, after the modules it imports. DLLs nobody imports (the renderer driver in
// e2driver\, loaded by name) are started by LoadLibraryA, as on Windows.
static uint8_t mod_started[64];
int win32_start_module(Cpu *c, const ModEnt *m) {
  unsigned idx = (unsigned)(m - mod_table);
  if (mod_started[idx]) return 1;
  mod_started[idx] = 1;
  for (const char *d = m->deps; *d;) {
    const char *e = strchr(d, ',');
    size_t n = e ? (size_t)(e - d) : strlen(d);
    char name[128];
    snprintf(name, sizeof name, "%.*s", (int)n, d);
    const ModEnt *dm = mod_by_name(name);
    if (dm && !win32_start_module(c, dm)) return 0;
    d += n;
    if (*d == ',') d++;
  }
  if (!m->is_dll || !m->entry) return 1;
  fprintf(stderr, "init %s\n", m->name);
  uint32_t args[3] = {m->base, 1 /* DLL_PROCESS_ATTACH */, 0};
  if (!rt_guest_call(c, m->entry, 3, args)) { fprintf(stderr, "%s: entry point returned FALSE\n", m->name); return 0; }
  return 1;
}

static void k_GetModuleHandleA(Cpu *c) {
  uint32_t name = ARG(0);
  if (!name) RET(1, exe()->base);
  uint32_t h = module_handle(P(name));
  if (!h && rt_trace) fprintf(stderr, "  GetModuleHandleA(\"%s\") -> 0\n", P(name));
  RET(1, h);
}
static void k_LoadLibraryA(Cpu *c) {
  uint32_t h = module_handle(P(ARG(0)));
  const ModEnt *own = mod_by_name(P(ARG(0)));
  if (own && !win32_start_module(c, own)) { last_error = 1114; RET(1, 0); }
  if (!h) fprintf(stderr, "  LoadLibraryA(\"%s\") -> 0 (not provided)\n", P(ARG(0)));
  last_error = h ? 0 : 126;
  RET(1, h);
}
static void k_GetModuleFileNameA(Cpu *c) {
  const ModEnt *m = ARG(0) ? mod_by_base(ARG(0)) : exe();
  char path[300];
  snprintf(path, sizeof path, EXE_DIR "%s", m ? m->name : "unknown");
  uint32_t n = (uint32_t)strlen(path), cap = ARG(2);
  if (n >= cap) n = cap ? cap - 1 : 0;
  memcpy(P(ARG(1)), path, n);
  if (cap) P(ARG(1))[n] = 0;
  RET(3, n);
}
static void k_GetProcAddress(Cpu *c) {
  const ModEnt *m = mod_by_base(ARG(0));
  uint32_t name = ARG(1), addr = 0;
  if (m && name > 0xFFFF)
    for (unsigned i = 0; i < sym_count; i++)
      if (!strcmp(sym_table[i].module, m->name) && !strcmp(sym_table[i].name, P(name))) { addr = sym_table[i].addr; break; }
  uint32_t si = (ARG(0) - SYSMOD_BASE) >> 16;
  if (!m && name > 0xFFFF && ARG(0) >= SYSMOD_BASE && si < sizeof sysmods / sizeof *sysmods) {
    char full[300];
    snprintf(full, sizeof full, "%s.dll!%s", sysmods[si], P(name));
    addr = rt_host_find(full);
  }
  if (!addr && rt_trace) fprintf(stderr, "  GetProcAddress(%08x, %s) -> 0\n", ARG(0), name > 0xFFFF ? P(name) : "#ordinal");
  RET(2, addr);
}

// ---- memory -----------------------------------------------------------------------------------------
static void k_HeapCreate(Cpu *c) { RET(3, FAKE_HEAP); }
static void k_GetProcessHeap(Cpu *c) { RET(0, FAKE_HEAP); }
static void k_HeapAlloc(Cpu *c) { RET(3, g_alloc(ARG(2), ARG(1) & 8)); }
static void k_HeapFree(Cpu *c) { g_free(ARG(2)); RET(3, 1); }
static void k_HeapReAlloc(Cpu *c) { RET(4, g_realloc(ARG(2), ARG(3), ARG(1) & 8)); }
static void k_HeapSize(Cpu *c) { RET(3, g_size(ARG(2))); }
static void k_GlobalAlloc(Cpu *c) { RET(2, g_alloc(ARG(1), ARG(0) & 0x40)); }
static void k_GlobalReAlloc(Cpu *c) { RET(3, g_realloc(ARG(0), ARG(1), ARG(2) & 0x40)); }
static void k_GlobalFree(Cpu *c) { g_free(ARG(0)); RET(1, 0); }
static void k_GlobalLock(Cpu *c) { RET(1, ARG(0)); }
static void k_GlobalSize(Cpu *c) { RET(1, g_size(ARG(0))); }
static void k_VirtualAlloc(Cpu *c) {
  uint32_t addr = ARG(0), size = (ARG(1) + 0xFFFF) & ~0xFFFFu;
  if (!addr) {
    if (va_top + (uint64_t)size > VA_HI) RET(4, 0);
    addr = va_top;
    va_top += size;
  }
  RET(4, addr); // every page of the guest space is already readable and writable
}
static void k_VirtualQuery(Cpu *c) {
  uint32_t a = ARG(0) & ~0xFFFu, o = ARG(1);
  w32(o, a); w32(o + 4, a); w32(o + 8, 4); w32(o + 12, 0x1000); w32(o + 16, 0x1000); w32(o + 20, 4); w32(o + 24, 0x20000);
  RET(3, 28);
}
static void k_VirtualProtect(Cpu *c) { if (ARG(3)) w32(ARG(3), 4); RET(4, 1); }

// ---- threads, TLS, locks: one thread so far -------------------------------------------------------------
static void k_TlsAlloc(Cpu *c) {
  for (uint32_t i = 0; i < 1088; i++)
    if (!tls_used[i]) { tls_used[i] = 1; tls[i] = 0; RET(0, i); }
  RET(0, 0xFFFFFFFF);
}
static void k_TlsFree(Cpu *c) { if (ARG(0) < 1088) tls_used[ARG(0)] = 0; RET(1, 1); }
static void k_TlsGetValue(Cpu *c) { last_error = 0; RET(1, ARG(0) < 1088 ? tls[ARG(0)] : 0); }
static void k_TlsSetValue(Cpu *c) { if (ARG(0) < 1088) tls[ARG(0)] = ARG(1); RET(2, 1); }
static void k_GetLastError(Cpu *c) { RET(0, last_error); }
static void k_SetLastError(Cpu *c) { last_error = ARG(0); RET(1, 0); }
static void k_InterlockedIncrement(Cpu *c) { uint32_t v = r32(ARG(0)) + 1; w32(ARG(0), v); RET(1, v); }
static void k_InterlockedDecrement(Cpu *c) { uint32_t v = r32(ARG(0)) - 1; w32(ARG(0), v); RET(1, v); }
static void k_InterlockedExchange(Cpu *c) { uint32_t v = r32(ARG(0)); w32(ARG(0), ARG(1)); RET(2, v); }
static void k_InterlockedCompareExchange(Cpu *c) { uint32_t v = r32(ARG(0)); if (v == ARG(2)) w32(ARG(0), ARG(1)); RET(3, v); }

// ---- process and system information -------------------------------------------------------------------
static void k_GetVersion(Cpu *c) { RET(0, 0x0A280105); } // Windows XP 5.1.2600
static void k_GetVersionExA(Cpu *c) {
  uint32_t o = ARG(0);
  w32(o + 4, 5); w32(o + 8, 1); w32(o + 12, 2600); w32(o + 16, 2);
  strcpy(P(o + 20), "Service Pack 2");
  RET(1, 1);
}
static void k_GetCommandLineA(Cpu *c) { RET(0, cmdline); }
static uint32_t cmdline_w;
static void k_GetCommandLineW(Cpu *c) { RET(0, cmdline_w); }
static void k_GetEnvironmentStrings(Cpu *c) { RET(0, env_a); }
static void k_GetEnvironmentStringsW(Cpu *c) { RET(0, env_w); }
static void k_GetStartupInfoA(Cpu *c) { memset(P(ARG(0)), 0, 68); w32(ARG(0), 68); RET(1, 0); }
static void k_GetCPInfo(Cpu *c) { memset(P(ARG(1)), 0, 20); w32(ARG(1), 1); w8(ARG(1) + 4, '?'); RET(2, 1); }
static void k_GetSystemInfo(Cpu *c) {
  uint32_t o = ARG(0);
  memset(P(o), 0, 36);
  w32(o + 4, 0x1000); w32(o + 8, 0x10000); w32(o + 12, 0x7FFEFFFF); w32(o + 16, 1); w32(o + 20, 1); w32(o + 24, 586); w32(o + 28, 0x10000); w16(o + 32, 6);
  RET(1, 0);
}
static void k_GlobalMemoryStatus(Cpu *c) {
  uint32_t o = ARG(0);
  w32(o, 32); w32(o + 4, 40); w32(o + 8, 1u << 30); w32(o + 12, 768u << 20); w32(o + 16, 0x7FFFFFFF); w32(o + 20, 0x60000000); w32(o + 24, 0x7FFE0000); w32(o + 28, 0x60000000);
  RET(1, 0);
}
static uint64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}
static void k_GetTickCount(Cpu *c) { RET(0, (uint32_t)(now_us() / 1000)); }
static void k_QueryPerformanceCounter(Cpu *c) { w64(ARG(0), now_us()); RET(1, 1); }
static void k_QueryPerformanceFrequency(Cpu *c) { w64(ARG(0), 1000000); RET(1, 1); }
static void k_GetSystemTimeAsFileTime(Cpu *c) { w64(ARG(0), ((uint64_t)time(0) + 11644473600ull) * 10000000ull); RET(1, 0); }
static void k_GetLocalTime(Cpu *c) {
  time_t t = time(0);
  struct tm *tm = localtime(&t);
  uint32_t o = ARG(0);
  w16(o, (uint16_t)(tm->tm_year + 1900)); w16(o + 2, (uint16_t)(tm->tm_mon + 1)); w16(o + 4, (uint16_t)tm->tm_wday); w16(o + 6, (uint16_t)tm->tm_mday);
  w16(o + 8, (uint16_t)tm->tm_hour); w16(o + 10, (uint16_t)tm->tm_min); w16(o + 12, (uint16_t)tm->tm_sec); w16(o + 14, 0);
  RET(1, 0);
}
static void k_GetTimeZoneInformation(Cpu *c) { memset(P(ARG(0)), 0, 172); RET(1, 0); }
static void k_OutputDebugStringA(Cpu *c) { fprintf(stderr, "[game] %s", P(ARG(0))); RET(1, 0); }
static void k_ExitProcess(Cpu *c) { fprintf(stderr, "ExitProcess(%u)\n", ARG(0)); exit((int)ARG(0)); }

// ---- strings and code pages: Windows-1252 treated as Latin-1 ----------------------------------------------
static void k_MultiByteToWideChar(Cpu *c) {
  uint32_t src = ARG(2), dst = ARG(4), cap = ARG(5);
  int32_t n = (int32_t)ARG(3);
  if (n < 0) n = (int32_t)strlen(P(src)) + 1;
  if (!cap) RET(6, n);
  if ((uint32_t)n > cap) { last_error = 122; RET(6, 0); }
  for (int32_t i = 0; i < n; i++) w16(dst + 2 * (uint32_t)i, r8(src + (uint32_t)i));
  RET(6, n);
}
static void k_WideCharToMultiByte(Cpu *c) {
  uint32_t src = ARG(2), dst = ARG(4), cap = ARG(5);
  int32_t n = (int32_t)ARG(3);
  if (n < 0) { n = 0; while (r16(src + 2 * (uint32_t)n)) n++; n++; }
  if (!cap) RET(8, n);
  if ((uint32_t)n > cap) { last_error = 122; RET(8, 0); }
  for (int32_t i = 0; i < n; i++) { uint16_t ch = r16(src + 2 * (uint32_t)i); w8(dst + (uint32_t)i, ch < 256 ? (uint8_t)ch : '?'); }
  RET(8, n);
}
static uint16_t ctype1(uint32_t ch) {
  uint16_t f = 0;
  if (ch > 255) return 0;
  if (isupper((int)ch)) f |= 0x101;
  if (islower((int)ch)) f |= 0x102;
  if (isdigit((int)ch)) f |= 4;
  if (isspace((int)ch)) f |= 8;
  if (ispunct((int)ch)) f |= 0x10;
  if (iscntrl((int)ch)) f |= 0x20;
  if (ch == ' ' || ch == '\t') f |= 0x40;
  if (isxdigit((int)ch)) f |= 0x80;
  return f;
}
static void k_GetStringTypeW(Cpu *c) {
  int32_t n = (int32_t)ARG(2);
  if (n < 0) { n = 0; while (r16(ARG(1) + 2 * (uint32_t)n)) n++; n++; }
  for (int32_t i = 0; i < n; i++) w16(ARG(3) + 2 * (uint32_t)i, ARG(0) == 1 ? ctype1(r16(ARG(1) + 2 * (uint32_t)i)) : 0);
  RET(4, 1);
}
static void k_GetStringTypeA(Cpu *c) { // (locale, type, src, count, out)
  int32_t n = (int32_t)ARG(3);
  if (n < 0) n = (int32_t)strlen(P(ARG(2))) + 1;
  for (int32_t i = 0; i < n; i++) w16(ARG(4) + 2 * (uint32_t)i, ARG(1) == 1 ? ctype1(r8(ARG(2) + (uint32_t)i)) : 0);
  RET(5, 1);
}
static uint32_t mapch(uint32_t flags, uint32_t ch) {
  if (ch < 256 && (flags & 0x100)) return (uint32_t)tolower((int)ch);
  if (ch < 256 && (flags & 0x200)) return (uint32_t)toupper((int)ch);
  return ch;
}
static void k_LCMapStringA(Cpu *c) { // (lcid, flags, src, srclen, dst, dstlen)
  int32_t n = (int32_t)ARG(3);
  if (n < 0) n = (int32_t)strlen(P(ARG(2))) + 1;
  if (!ARG(5)) RET(6, n);
  if ((uint32_t)n > ARG(5)) RET(6, 0);
  for (int32_t i = 0; i < n; i++) w8(ARG(4) + (uint32_t)i, (uint8_t)mapch(ARG(1), r8(ARG(2) + (uint32_t)i)));
  RET(6, n);
}
static void k_LCMapStringW(Cpu *c) {
  int32_t n = (int32_t)ARG(3);
  if (n < 0) { n = 0; while (r16(ARG(2) + 2 * (uint32_t)n)) n++; n++; }
  if (!ARG(5)) RET(6, n);
  if ((uint32_t)n > ARG(5)) RET(6, 0);
  for (int32_t i = 0; i < n; i++) w16(ARG(4) + 2 * (uint32_t)i, (uint16_t)mapch(ARG(1), r16(ARG(2) + 2 * (uint32_t)i)));
  RET(6, n);
}
static void k_GetLocaleInfoA(Cpu *c) { // (lcid, type, buf, n)
  const char *v = (ARG(1) & 0xFFFF) == 0x1004 ? "1252" : (ARG(1) & 0xFFFF) == 0x0E ? "." : "";
  uint32_t n = (uint32_t)strlen(v) + 1;
  if (!ARG(3)) RET(4, n);
  if (n > ARG(3)) RET(4, 0);
  memcpy(P(ARG(2)), v, n);
  RET(4, n);
}
static void k_lstrlenA(Cpu *c) { RET(1, ARG(0) ? strlen(P(ARG(0))) : 0); }
static void k_lstrcpyA(Cpu *c) { strcpy(P(ARG(0)), P(ARG(1))); RET(2, ARG(0)); }
static void k_lstrcatA(Cpu *c) { strcat(P(ARG(0)), P(ARG(1))); RET(2, ARG(0)); }
static void k_lstrcmpA(Cpu *c) { int r = strcmp(P(ARG(0)), P(ARG(1))); RET(2, (r > 0) - (r < 0)); }
static void k_lstrcmpiA(Cpu *c) { int r = strcasecmp(P(ARG(0)), P(ARG(1))); RET(2, (r > 0) - (r < 0)); }
static void k_lstrcpynA(Cpu *c) {
  uint32_t n = ARG(2);
  if (n) { strncpy(P(ARG(0)), P(ARG(1)), n - 1); P(ARG(0))[n - 1] = 0; }
  RET(3, ARG(0));
}

static void u_RegisterWindowMessageA(Cpu *c) { static uint32_t next = 0xC000; RET(1, next++); }
static void u_GetSystemMetrics(Cpu *c) {
  switch (ARG(0)) {
    case 0: RET(1, 1024); // SM_CXSCREEN
    case 1: RET(1, 768);  // SM_CYSCREEN
    case 16: RET(1, 1024); // SM_CXFULLSCREEN
    case 17: RET(1, 768);  // SM_CYFULLSCREEN
    case 2: case 3: RET(1, 16);  // scroll bar sizes
    case 4: RET(1, 19);   // SM_CYCAPTION
    case 5: case 6: RET(1, 1);   // border
    case 11: case 12: RET(1, 32); // icon
    case 13: case 14: RET(1, 32); // cursor
    case 32: case 33: RET(1, 4);  // frame
    case 49: case 50: RET(1, 16); // small icon
    case 80: RET(1, 1);   // SM_CMONITORS
    default: RET(1, 0);
  }
}
static void u_GetSysColor(Cpu *c) { RET(1, ARG(0) == 5 || ARG(0) == 15 ? 0xC0C0C0 : 0); }
static void g_GetDeviceCaps(Cpu *c) {
  switch (ARG(1)) {
    case 8: RET(2, 1024);  // HORZRES
    case 10: RET(2, 768);  // VERTRES
    case 12: RET(2, 32);   // BITSPIXEL
    case 14: RET(2, 1);    // PLANES
    case 88: case 90: RET(2, 96); // LOGPIXELSX/Y
    default: RET(2, 0);
  }
}

// ---- resources: read straight from the module's own resource section in guest memory ------------------------
static uint32_t res_find_entry(uint32_t root, uint32_t dir, uint32_t key) { // key: integer id or guest string
  uint32_t named = r16(dir + 12), ids = r16(dir + 14);
  if (key >= 0x10000 && P(key)[0] == '#') key = (uint32_t)atoi(P(key) + 1);
  for (uint32_t i = 0; i < named + ids; i++) {
    uint32_t e = dir + 16 + 8 * i, name = r32(e);
    if (key < 0x10000) {
      if (!(name & 0x80000000u) && name == key) return r32(e + 4);
    } else if (name & 0x80000000u) {
      uint32_t ws = root + (name & 0x7FFFFFFF), len = r16(ws), k;
      const char *want = P(key);
      if (strlen(want) != len) continue;
      for (k = 0; k < len && toupper((unsigned char)want[k]) == toupper(r16(ws + 2 + 2 * k) & 0xFF); k++) {}
      if (k == len) return r32(e + 4);
    }
  }
  return 0;
}
static void k_FindResourceA(Cpu *c) { // (module, name, type) -> address of the resource's data entry
  uint32_t base = ARG(0) ? ARG(0) : exe()->base;
  if (!mod_by_base(base)) RET(3, 0);
  uint32_t opt = base + r32(base + 0x3C) + 24, root = r32(opt + 96 + 16);
  if (!root) RET(3, 0);
  root += base;
  uint32_t e = res_find_entry(root, root, ARG(2));
  if (e & 0x80000000u) e = res_find_entry(root, root + (e & 0x7FFFFFFF), ARG(1));
  if (e & 0x80000000u) { uint32_t d = root + (e & 0x7FFFFFFF); e = r16(d + 12) + r16(d + 14) ? r32(d + 16 + 4) : 0; } // first language
  else e = 0;
  if (!e || (e & 0x80000000u)) { last_error = 1814; RET(3, 0); }
  RET(3, root + e);
}
static void k_LoadResource(Cpu *c) { uint32_t base = ARG(0) ? ARG(0) : exe()->base; RET(2, ARG(1) ? base + r32(ARG(1)) : 0); }
// An accelerator table is the module's own RT_ACCELERATOR resource; its handle is the address of the entries.
static void u_LoadAcceleratorsA(Cpu *c) { // (module, name)
  uint32_t base = ARG(0) ? ARG(0) : exe()->base;
  if (!mod_by_base(base)) RET(2, 0);
  uint32_t opt = base + r32(base + 0x3C) + 24, root = r32(opt + 96 + 16);
  if (!root) RET(2, 0);
  root += base;
  uint32_t e = res_find_entry(root, root, 9); // RT_ACCELERATOR
  if (e & 0x80000000u) e = res_find_entry(root, root + (e & 0x7FFFFFFF), ARG(1));
  if (e & 0x80000000u) { uint32_t d = root + (e & 0x7FFFFFFF); e = r16(d + 12) + r16(d + 14) ? r32(d + 16 + 4) : 0; }
  else e = 0;
  if (!e || (e & 0x80000000u)) { last_error = 1814; RET(2, 0); }
  RET(2, base + r32(root + e));
}
static void k_SizeofResource(Cpu *c) { RET(2, ARG(1) ? r32(ARG(1) + 4) : 0); }
static void k_LockResource(Cpu *c) { RET(1, ARG(0)); }

static void k_GetComputerNameA(Cpu *c) { strcpy(P(ARG(0)), "MAXPC"); w32(ARG(1), 5); RET(2, 1); }

// ---- shlwapi path helpers ---------------------------------------------------------------------------------
static void s_PathFindExtensionA(Cpu *c) {
  char *s = P(ARG(0)), *dot = 0, *q;
  for (q = s; *q; q++) { if (*q == '.') dot = q; else if (*q == '\\' || *q == ' ') dot = 0; }
  RET(1, ARG(0) + (uint32_t)((dot ? dot : q) - s));
}
static void s_PathFindFileNameA(Cpu *c) {
  char *s = P(ARG(0)), *base = s;
  for (char *q = s; *q; q++) if ((*q == '\\' || *q == '/' || *q == ':') && q[1] && q[1] != '\\' && q[1] != '/') base = q + 1;
  RET(1, ARG(0) + (uint32_t)(base - s));
}
static void s_PathIsUNCA(Cpu *c) { RET(1, P(ARG(0))[0] == '\\' && P(ARG(0))[1] == '\\'); }
static void s_PathRemoveExtensionA(Cpu *c) {
  char *s = P(ARG(0)), *dot = 0, *q;
  for (q = s; *q; q++) { if (*q == '.') dot = q; else if (*q == '\\' || *q == ' ') dot = 0; }
  if (dot) *dot = 0;
  RET(1, 0);
}
static void s_PathStripToRootA(Cpu *c) {
  char *s = P(ARG(0));
  if (isalpha((unsigned char)s[0]) && s[1] == ':') { s[2] = '\\'; s[3] = 0; RET(1, 1); }
  s[0] = 0;
  RET(1, 0);
}
static void k_MulDiv(Cpu *c) {
  int64_t a = (int32_t)ARG(0), b = (int32_t)ARG(1), d = (int32_t)ARG(2);
  if (!d) RET(3, 0xFFFFFFFF);
  int64_t p = a * b, h = (d < 0 ? -d : d) / 2;
  RET(3, (uint32_t)(int32_t)((p + ((p < 0) != (d < 0) ? -h : h)) / d));
}
// Atoms: small integers that name strings.
static char *atoms[512];
static void k_GlobalAddAtomA(Cpu *c) {
  uint32_t name = ARG(0);
  if (name < 0x10000) RET(1, name);
  for (int i = 0; i < 512; i++) {
    if (atoms[i] && !strcasecmp(atoms[i], P(name))) RET(1, 0xC000 + (uint32_t)i);
    if (!atoms[i]) { atoms[i] = strdup(P(name)); RET(1, 0xC000 + (uint32_t)i); }
  }
  RET(1, 0);
}
static void k_GlobalFindAtomA(Cpu *c) {
  for (int i = 0; i < 512 && atoms[i]; i++)
    if (!strcasecmp(atoms[i], P(ARG(0)))) RET(1, 0xC000 + (uint32_t)i);
  RET(1, 0);
}

static uint32_t put_str(uint32_t buf, uint32_t cap, const char *v) { // returns the length, or the size needed
  uint32_t n = (uint32_t)strlen(v);
  if (n + 1 > cap) return n + 1;
  memcpy(P(buf), v, n + 1);
  return n;
}
static void k_GetWindowsDirectoryA(Cpu *c) { RET(2, put_str(ARG(0), ARG(1), "C:\\WINDOWS")); }
static void k_GetSystemDirectoryA(Cpu *c) { RET(2, put_str(ARG(0), ARG(1), "C:\\WINDOWS\\system32")); }
static void k_GetTempPathA(Cpu *c) { RET(2, put_str(ARG(1), ARG(0), "C:\\TEMP\\")); }

// C++ exceptions are not unwound yet. Report what was thrown, then stop.
static int printable(uint32_t a) {
  if (a < 0x10000 || a > 0xF0000000u) return 0;
  int n = 0;
  for (const unsigned char *q = (const unsigned char *)P(a); *q && n < 400; q++, n++) if (*q < 9 || *q > 126) return 0;
  return n >= 4;
}
static void k_RaiseException(Cpu *c) { // (code, flags, count, arguments)
  uint32_t code = ARG(0), n = ARG(2), a = ARG(3);
  fprintf(stderr, "RaiseException code=%08x\n", code);
  if (code == 0xE06D7363u && n >= 3) {
    uint32_t obj = r32(a + 4), info = r32(a + 8);
    uint32_t types = info ? r32(info + 12) : 0, t0 = types && r32(types) ? r32(types + 4) : 0, desc = t0 ? r32(t0 + 4) : 0;
    if (desc) fprintf(stderr, "  C++ type %s\n", P(desc + 8));
    for (uint32_t o = 0; o < 64 && obj; o += 4) {
      uint32_t v = r32(obj + o);
      if (printable(v)) fprintf(stderr, "  object+%u -> \"%s\"\n", o, P(v));
    }
    if (printable(obj)) fprintf(stderr, "  object: \"%s\"\n", P(obj));
  }
  rt_trap(c, 0, "C++ exception thrown (unwinding is not implemented)");
}
// ---- registration -------------------------------------------------------------------------------------
static const struct { const char *name; HostFn fn; } fns[] = {
  {"kernel32.dll!RaiseException", k_RaiseException},
  {"shlwapi.dll!PathFindExtensionA", s_PathFindExtensionA}, {"shlwapi.dll!PathFindFileNameA", s_PathFindFileNameA},
  {"shlwapi.dll!PathIsUNCA", s_PathIsUNCA}, {"shlwapi.dll!PathRemoveExtensionA", s_PathRemoveExtensionA},
  {"shlwapi.dll!PathStripToRootA", s_PathStripToRootA}, {"kernel32.dll!MulDiv", k_MulDiv},
  {"kernel32.dll!GlobalAddAtomA", k_GlobalAddAtomA}, {"kernel32.dll!GlobalFindAtomA", k_GlobalFindAtomA},
  {"user32.dll!LoadAcceleratorsA", u_LoadAcceleratorsA}, {"kernel32.dll!FindResourceA", k_FindResourceA}, {"kernel32.dll!LoadResource", k_LoadResource},
  {"kernel32.dll!SizeofResource", k_SizeofResource}, {"kernel32.dll!LockResource", k_LockResource},
  {"kernel32.dll!GetComputerNameA", k_GetComputerNameA},
  {"kernel32.dll!GetCommandLineW", k_GetCommandLineW}, {"user32.dll!RegisterWindowMessageA", u_RegisterWindowMessageA}, {"user32.dll!RegisterClipboardFormatA", u_RegisterWindowMessageA},
  {"user32.dll!GetSystemMetrics", u_GetSystemMetrics}, {"user32.dll!GetSysColor", u_GetSysColor}, {"gdi32.dll!GetDeviceCaps", g_GetDeviceCaps},
  {"kernel32.dll!GetWindowsDirectoryA", k_GetWindowsDirectoryA}, {"kernel32.dll!GetSystemDirectoryA", k_GetSystemDirectoryA},
  {"kernel32.dll!GetTempPathA", k_GetTempPathA},
  {"kernel32.dll!GetModuleHandleA", k_GetModuleHandleA}, {"kernel32.dll!LoadLibraryA", k_LoadLibraryA},
  {"kernel32.dll!GetModuleFileNameA", k_GetModuleFileNameA}, {"kernel32.dll!GetProcAddress", k_GetProcAddress},
  {"kernel32.dll!HeapCreate", k_HeapCreate}, {"kernel32.dll!GetProcessHeap", k_GetProcessHeap}, {"kernel32.dll!HeapAlloc", k_HeapAlloc},
  {"kernel32.dll!HeapFree", k_HeapFree}, {"kernel32.dll!HeapReAlloc", k_HeapReAlloc}, {"kernel32.dll!HeapSize", k_HeapSize},
  {"kernel32.dll!GlobalAlloc", k_GlobalAlloc}, {"kernel32.dll!GlobalReAlloc", k_GlobalReAlloc}, {"kernel32.dll!GlobalFree", k_GlobalFree},
  {"kernel32.dll!GlobalLock", k_GlobalLock}, {"kernel32.dll!LocalLock", k_GlobalLock}, {"kernel32.dll!GlobalHandle", k_GlobalLock}, {"kernel32.dll!GlobalSize", k_GlobalSize},
  {"kernel32.dll!LocalAlloc", k_GlobalAlloc}, {"kernel32.dll!LocalReAlloc", k_GlobalReAlloc}, {"kernel32.dll!LocalFree", k_GlobalFree},
  {"kernel32.dll!VirtualAlloc", k_VirtualAlloc}, {"kernel32.dll!VirtualQuery", k_VirtualQuery}, {"kernel32.dll!VirtualProtect", k_VirtualProtect},
  {"kernel32.dll!TlsAlloc", k_TlsAlloc}, {"kernel32.dll!TlsFree", k_TlsFree}, {"kernel32.dll!TlsGetValue", k_TlsGetValue},
  {"kernel32.dll!TlsSetValue", k_TlsSetValue}, {"kernel32.dll!GetLastError", k_GetLastError}, {"kernel32.dll!SetLastError", k_SetLastError},
  {"kernel32.dll!InterlockedIncrement", k_InterlockedIncrement}, {"kernel32.dll!InterlockedDecrement", k_InterlockedDecrement},
  {"kernel32.dll!InterlockedExchange", k_InterlockedExchange}, {"kernel32.dll!InterlockedCompareExchange", k_InterlockedCompareExchange},
  {"kernel32.dll!GetVersion", k_GetVersion}, {"kernel32.dll!GetVersionExA", k_GetVersionExA}, {"kernel32.dll!GetCommandLineA", k_GetCommandLineA},
  {"kernel32.dll!GetEnvironmentStrings", k_GetEnvironmentStrings}, {"kernel32.dll!GetEnvironmentStringsW", k_GetEnvironmentStringsW},
  {"kernel32.dll!GetStartupInfoA", k_GetStartupInfoA}, {"kernel32.dll!GetCPInfo", k_GetCPInfo}, {"kernel32.dll!GetSystemInfo", k_GetSystemInfo},
  {"kernel32.dll!GlobalMemoryStatus", k_GlobalMemoryStatus}, {"kernel32.dll!GetTickCount", k_GetTickCount},
  {"winmm.dll!timeGetTime", k_GetTickCount}, {"kernel32.dll!QueryPerformanceCounter", k_QueryPerformanceCounter},
  {"kernel32.dll!QueryPerformanceFrequency", k_QueryPerformanceFrequency}, {"kernel32.dll!GetSystemTimeAsFileTime", k_GetSystemTimeAsFileTime},
  {"kernel32.dll!GetLocalTime", k_GetLocalTime}, {"kernel32.dll!GetSystemTime", k_GetLocalTime},
  {"kernel32.dll!GetTimeZoneInformation", k_GetTimeZoneInformation}, {"kernel32.dll!OutputDebugStringA", k_OutputDebugStringA},
  {"kernel32.dll!ExitProcess", k_ExitProcess}, {"kernel32.dll!MultiByteToWideChar", k_MultiByteToWideChar},
  {"kernel32.dll!WideCharToMultiByte", k_WideCharToMultiByte}, {"kernel32.dll!GetStringTypeW", k_GetStringTypeW},
  {"kernel32.dll!GetStringTypeA", k_GetStringTypeA}, {"kernel32.dll!GetStringTypeExA", k_GetStringTypeA},
  {"kernel32.dll!LCMapStringA", k_LCMapStringA}, {"kernel32.dll!LCMapStringW", k_LCMapStringW}, {"kernel32.dll!GetLocaleInfoA", k_GetLocaleInfoA},
  {"kernel32.dll!lstrlenA", k_lstrlenA}, {"kernel32.dll!lstrcpyA", k_lstrcpyA}, {"kernel32.dll!lstrcatA", k_lstrcatA},
  {"kernel32.dll!lstrcmpA", k_lstrcmpA}, {"kernel32.dll!lstrcmpiA", k_lstrcmpiA}, {"kernel32.dll!lstrcpynA", k_lstrcpynA},
};

// Calls that only need to return a fixed value: {name, number of arguments, result}.
static const struct { const char *name; int nargs; uint32_t ret; } stubs[] = {
  // Windowing and drawing objects the MFC framework sets up at start: fake handles, nothing is drawn through them.
  {"user32.dll!GetDC", 1, 0x00DC0001}, {"user32.dll!ReleaseDC", 2, 1}, {"user32.dll!LoadCursorA", 2, 0x00C00001},
  {"user32.dll!LoadIconA", 2, 0x00C00002}, {"user32.dll!GetSysColorBrush", 1, 0x00B00001}, {"gdi32.dll!GetStockObject", 1, 0x00B00002},
  {"gdi32.dll!CreateSolidBrush", 1, 0x00B00003}, {"gdi32.dll!DeleteObject", 1, 1}, {"user32.dll!GetDesktopWindow", 0, 0x00010010},
  {"user32.dll!CallNextHookEx", 4, 0},
  {"user32.dll!GetKeyState", 1, 0}, {"user32.dll!GetAsyncKeyState", 1, 0}, {"user32.dll!GetCursorPos", 1, 1},
  {"user32.dll!SystemParametersInfoA", 4, 0}, {"user32.dll!GetMessageTime", 0, 0}, {"user32.dll!GetMessagePos", 0, 0},
  {"gdi32.dll!CreateCompatibleDC", 1, 0x00DC0002}, {"gdi32.dll!DeleteDC", 1, 1}, {"gdi32.dll!CreateBitmap", 5, 0x00B00004},
  {"gdi32.dll!CreatePatternBrush", 1, 0x00B00005}, {"gdi32.dll!CreatePen", 3, 0x00B00006}, {"gdi32.dll!GetTextMetricsA", 2, 0},
  {"gdi32.dll!SelectObject", 2, 0x00B00002}, {"ole32.dll!OleInitialize", 1, 0}, {"ole32.dll!CoInitialize", 1, 0}, {"ole32.dll!CoUninitialize", 0, 0},
  {"kernel32.dll!GlobalDeleteAtom", 1, 0}, {"kernel32.dll!GlobalFlags", 1, 0}, {"kernel32.dll!LocalUnlock", 1, 1},
  {"kernel32.dll!FreeResource", 1, 0},
  // Locks and events: placeholders while everything runs on one thread. Real ones come with threads.
  {"kernel32.dll!CreateMutexA", 3, 0x00E00001}, {"kernel32.dll!CreateEventA", 4, 0x00E00002}, {"kernel32.dll!CreateSemaphoreA", 4, 0x00E00003},
  {"kernel32.dll!ReleaseMutex", 1, 1}, {"kernel32.dll!SetEvent", 1, 1}, {"kernel32.dll!ReleaseSemaphore", 3, 1},
  {"kernel32.dll!WaitForSingleObject", 2, 0}, {"kernel32.dll!WaitForMultipleObjects", 4, 0},
  {"advapi32.dll!RegDeleteKeyA", 2, 0}, {"advapi32.dll!RegEnumKeyA", 4, 259}, {"advapi32.dll!RegEnumKeyExA", 8, 259},
  {"advapi32.dll!RegQueryValueA", 4, 2}, {"advapi32.dll!RegSetValueA", 5, 0}, {"kernel32.dll!SetFileAttributesA", 2, 1},
  {"kernel32.dll!SetFileTime", 4, 1}, {"kernel32.dll!GetDriveTypeA", 1, 3}, {"kernel32.dll!GetLogicalDrives", 0, 4},
  {"kernel32.dll!SearchPathA", 6, 0}, {"kernel32.dll!WritePrivateProfileStringA", 4, 1}, {"kernel32.dll!LockFile", 5, 1},
  {"kernel32.dll!UnlockFile", 5, 1}, {"kernel32.dll!OpenFileMappingA", 3, 0},
  {"kernel32.dll!SetThreadPriority", 2, 1}, {"kernel32.dll!GetThreadPriority", 1, 0}, {"kernel32.dll!SetPriorityClass", 2, 1},
  {"kernel32.dll!GetPriorityClass", 1, 0x20},
  // Window calls with nothing behind them yet: no drawing, no menus, no cursor.
  {"user32.dll!UpdateWindow", 1, 1}, {"user32.dll!InvalidateRect", 3, 1}, {"user32.dll!ValidateRect", 2, 1}, 
  {"user32.dll!ShowCursor", 1, 0}, {"user32.dll!SetCursor", 1, 0}, {"user32.dll!ClipCursor", 1, 1}, {"user32.dll!SetCursorPos", 2, 1},
  {"user32.dll!IsIconic", 1, 0}, {"user32.dll!IsZoomed", 1, 0}, {"user32.dll!GetMenu", 1, 0}, {"user32.dll!SetMenu", 2, 1},
  {"user32.dll!GetSystemMenu", 2, 0}, {"user32.dll!GetWindow", 2, 0}, {"user32.dll!GetTopWindow", 1, 0}, {"user32.dll!GetLastActivePopup", 1, 0},
  {"user32.dll!IsChild", 2, 0}, {"user32.dll!SetTimer", 4, 1}, {"user32.dll!KillTimer", 2, 1}, {"user32.dll!WaitMessage", 0, 1},
  {"user32.dll!BringWindowToTop", 1, 1}, {"user32.dll!GetQueueStatus", 1, 0}, {"user32.dll!MessageBeep", 1, 1},
  {"user32.dll!FindWindowA", 2, 0},
  {"kernel32.dll!IsProcessorFeaturePresent", 1, 0},
  {"kernel32.dll!HeapDestroy", 1, 1}, {"kernel32.dll!HeapValidate", 3, 1}, {"kernel32.dll!VirtualFree", 3, 1},
  {"kernel32.dll!GlobalUnlock", 1, 1}, {"kernel32.dll!FreeLibrary", 1, 1}, {"kernel32.dll!DisableThreadLibraryCalls", 1, 1},
  {"kernel32.dll!GetCurrentThreadId", 0, 1}, {"kernel32.dll!GetCurrentProcessId", 0, 1000}, {"kernel32.dll!GetCurrentThread", 0, 0xFFFFFFFE},
  {"kernel32.dll!GetCurrentProcess", 0, 0xFFFFFFFF}, {"kernel32.dll!InitializeCriticalSection", 1, 0},
  {"kernel32.dll!InitializeCriticalSectionAndSpinCount", 2, 1}, {"kernel32.dll!EnterCriticalSection", 1, 0},
  {"kernel32.dll!LeaveCriticalSection", 1, 0}, {"kernel32.dll!DeleteCriticalSection", 1, 0}, {"kernel32.dll!FreeEnvironmentStringsA", 1, 1},
  {"kernel32.dll!FreeEnvironmentStringsW", 1, 1}, {"kernel32.dll!GetEnvironmentVariableA", 3, 0}, {"kernel32.dll!GetStdHandle", 1, 0},
  {"kernel32.dll!GetFileType", 1, 0}, {"kernel32.dll!SetHandleCount", 1, 32}, {"kernel32.dll!GetACP", 0, 1252}, {"kernel32.dll!GetOEMCP", 0, 437},
  {"kernel32.dll!IsValidCodePage", 1, 1}, {"kernel32.dll!GetUserDefaultLCID", 0, 0x409}, {"kernel32.dll!GetSystemDefaultLCID", 0, 0x409},
  {"kernel32.dll!GetThreadLocale", 0, 0x409}, {"kernel32.dll!IsValidLocale", 2, 1}, {"kernel32.dll!EnumSystemLocalesA", 2, 1},
  {"kernel32.dll!GetUserDefaultLangID", 0, 0x409}, {"kernel32.dll!GetSystemDefaultLangID", 0, 0x409},
  {"kernel32.dll!SetUnhandledExceptionFilter", 1, 0}, {"kernel32.dll!IsDebuggerPresent", 0, 0}, {"kernel32.dll!SetErrorMode", 1, 0},
  {"kernel32.dll!IsBadReadPtr", 2, 0}, {"kernel32.dll!IsBadWritePtr", 2, 0}, {"kernel32.dll!IsBadCodePtr", 1, 0}, {"kernel32.dll!Sleep", 1, 0},
  {"kernel32.dll!CloseHandle", 1, 1}, {"kernel32.dll!SetConsoleCtrlHandler", 2, 1}, {"kernel32.dll!FlushFileBuffers", 1, 1},
};
static int stub_of[4096];

static void stub(Cpu *c) {
  int s = stub_of[rt_host_id];
  c->eax = stubs[s].ret;
  c->esp += 4 + 4 * (uint32_t)stubs[s].nargs;
}

void win32_init(void) {
  for (unsigned s = 0; s < sizeof stubs / sizeof *stubs; s++)
    for (unsigned i = 0; i < host_import_count && i < 4096; i++)
      if (!strcmp(host_import_names[i], stubs[s].name)) { stub_of[i] = (int)s; rt_host_register(stubs[s].name, stub); }
  for (unsigned i = 0; i < sizeof fns / sizeof *fns; i++) rt_host_register(fns[i].name, fns[i].fn);
  files_init();
  d3d8_init();
  window_init(); dinput_init(); dsound_init();
  // -nodialog is the game's own switch for skipping its settings launcher. MP2_ARGS replaces the switches.
  char cl[600];
  const char *args = getenv("MP2_ARGS");
  snprintf(cl, sizeof cl, "\"" EXE_DIR "MaxPayne2.exe\" %s", args ? args : "-nodialog");
  cmdline = g_strdup(cl);
  cmdline_w = g_alloc(2 * (uint32_t)strlen(P(cmdline)) + 2, 1);
  for (uint32_t i = 0; P(cmdline)[i]; i++) w16(cmdline_w + 2 * i, (uint8_t)P(cmdline)[i]);
  env_a = g_alloc(4, 1);
  env_w = g_alloc(8, 1);
}
