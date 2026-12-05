// Threads, locks, events and waits.
// Each game thread is a host thread with its own Cpu. Only one runs game code at a time: a thread holds the
// "baton" while it runs and hands it over when it waits, sleeps, or every so often at a Windows call.
// That keeps the translated code and this Windows layer free of data races without changing what the game sees.
#include "win32.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define HSYNC0 0x00E10000u
#define MAXOBJ 4096
#define INFINITE 0xFFFFFFFFu
#define WAIT_TIMEOUT 258u
enum { O_FREE, O_EVENT, O_MUTEX, O_SEM, O_THREAD };

typedef struct Thread {
  Cpu cpu;
  Cpu *c;             // the main thread uses the launcher's Cpu
  uint32_t id, start, param, exit_code, stack, teb;
  int suspended, finished;
  uint32_t tls[1088];
  pthread_t host;
} Thread;
typedef struct Obj {
  int type, manual, signaled; // event
  uint32_t owner, count, max; // mutex: owner thread id and recursion; semaphore: count and limit
  Thread *thread;
  char name[64];
} Obj;
static Obj objs[MAXOBJ];
static Thread main_thread;
static __thread Thread *cur;
static uint32_t next_tid = 2;
static uint8_t tls_used[1088];

// ---- the baton -----------------------------------------------------------------------------------------------
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_baton = PTHREAD_COND_INITIALIZER, cv_change = PTHREAD_COND_INITIALIZER;
static int held, want;          // someone runs game code; how many are queued for the baton
static uint64_t turns, changes; // counts hand-overs and state changes, so sleepers can tell something happened
static int live_threads = 1, sleepers;

static void baton_take_raw(void) {
  pthread_mutex_lock(&m);
  want++;
  while (held) pthread_cond_wait(&cv_baton, &m);
  want--;
  held = 1;
  turns++;
  pthread_cond_broadcast(&cv_change);
  pthread_mutex_unlock(&m);
}
// Take the baton. A thread that was suspended meanwhile (SuspendThread) hands it straight back until resumed.
static void baton_take(void) {
  baton_take_raw();
  while (cur && cur->suspended) {
    sleepers++;
    pthread_mutex_lock(&m);
    uint64_t seen = changes;
    held = 0;
    pthread_cond_signal(&cv_baton);
    while (changes == seen) pthread_cond_wait(&cv_change, &m);
    pthread_mutex_unlock(&m);
    baton_take_raw();
    sleepers--;
  }
}
static void baton_give(void) {
  pthread_mutex_lock(&m);
  held = 0;
  pthread_cond_signal(&cv_baton);
  pthread_mutex_unlock(&m);
}
static void deadline_after(struct timespec *ts, uint32_t ms) {
  clock_gettime(CLOCK_REALTIME, ts);
  ts->tv_sec += ms / 1000;
  ts->tv_nsec += (long)(ms % 1000) * 1000000L;
  if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}
// Let a queued thread run, then carry on.
static void baton_yield(void) {
  pthread_mutex_lock(&m);
  if (!want) { pthread_mutex_unlock(&m); return; }
  uint64_t t = turns;
  held = 0;
  pthread_cond_signal(&cv_baton);
  struct timespec ts;
  deadline_after(&ts, 2);
  while (turns == t && want)
    if (pthread_cond_timedwait(&cv_change, &m, &ts)) break;
  pthread_mutex_unlock(&m);
  baton_take();
}
// Something a waiting thread may be waiting for has changed. Called with the baton.
static void changed(void) {
  pthread_mutex_lock(&m);
  changes++;
  pthread_cond_broadcast(&cv_change);
  pthread_mutex_unlock(&m);
}
// Give up the baton until something changes or the deadline passes. Returns 0 at the deadline.
static int sleep_until_change(const struct timespec *deadline) {
  int ok = 1;
  sleepers++;
  pthread_mutex_lock(&m);
  uint64_t seen = changes; // nothing can change before the baton is given up below
  held = 0;
  pthread_cond_signal(&cv_baton);
  while (changes == seen) {
    if (!deadline) pthread_cond_wait(&cv_change, &m);
    else if (pthread_cond_timedwait(&cv_change, &m, deadline) == ETIMEDOUT) { ok = 0; break; }
  }
  pthread_mutex_unlock(&m);
  baton_take();
  sleepers--;
  return ok;
}
static void yield_hook(void) { if (live_threads > 1) baton_yield(); }

// ---- thread-local storage ------------------------------------------------------------------------------------
static void k_TlsAlloc(Cpu *c) {
  for (uint32_t i = 0; i < 1088; i++)
    if (!tls_used[i]) {
      tls_used[i] = 1;
      main_thread.tls[i] = 0;
      for (int k = 0; k < MAXOBJ; k++) if (objs[k].type == O_THREAD) objs[k].thread->tls[i] = 0;
      RET(0, i);
    }
  RET(0, 0xFFFFFFFFu);
}
static void k_TlsFree(Cpu *c) { if (ARG(0) < 1088) tls_used[ARG(0)] = 0; RET(1, 1); }
static void k_TlsGetValue(Cpu *c) { last_error = 0; RET(1, ARG(0) < 1088 ? cur->tls[ARG(0)] : 0); }
static void k_TlsSetValue(Cpu *c) { if (ARG(0) < 1088) cur->tls[ARG(0)] = ARG(1); RET(2, 1); }

// ---- critical sections: the game's own 24-byte structure holds the state -------------------------------------
// +4 lock count (-1 when free), +8 recursion count, +12 owning thread id.
static void k_InitializeCriticalSection(Cpu *c) { memset(P(ARG(0)), 0, 24); w32(ARG(0) + 4, 0xFFFFFFFFu); RET(1, 0); }
static void k_InitializeCriticalSectionAndSpinCount(Cpu *c) { memset(P(ARG(0)), 0, 24); w32(ARG(0) + 4, 0xFFFFFFFFu); RET(2, 1); }
static void k_DeleteCriticalSection(Cpu *c) { memset(P(ARG(0)), 0, 24); RET(1, 0); }
static int cs_try(uint32_t cs) {
  if (r32(cs + 8) && r32(cs + 12) != cur->id) return 0;
  w32(cs + 12, cur->id);
  w32(cs + 8, r32(cs + 8) + 1);
  w32(cs + 4, r32(cs + 4) + 1);
  return 1;
}
static void k_EnterCriticalSection(Cpu *c) {
  while (!cs_try(ARG(0))) sleep_until_change(0);
  RET(1, 0);
}
static void k_TryEnterCriticalSection(Cpu *c) { RET(1, cs_try(ARG(0))); }
static void k_LeaveCriticalSection(Cpu *c) {
  uint32_t cs = ARG(0), n = r32(cs + 8);
  if (n) {
    w32(cs + 8, n - 1);
    w32(cs + 4, r32(cs + 4) - 1);
    if (n == 1) { w32(cs + 12, 0); changed(); }
  }
  RET(1, 0);
}

// ---- events, mutexes, semaphores -----------------------------------------------------------------------------
static uint32_t obj_new(int type, const char *name, int *existed) {
  *existed = 0;
  if (name && *name)
    for (uint32_t i = 0; i < MAXOBJ; i++)
      if (objs[i].type == type && !strcmp(objs[i].name, name)) { *existed = 1; return HSYNC0 + 4 * i; }
  for (uint32_t i = 0; i < MAXOBJ; i++)
    if (objs[i].type == O_FREE) {
      memset(&objs[i], 0, sizeof *objs);
      objs[i].type = type;
      if (name) snprintf(objs[i].name, sizeof objs[i].name, "%s", name);
      return HSYNC0 + 4 * i;
    }
  fprintf(stderr, "out of synchronisation objects\n");
  exit(2);
}
static Obj *obj_at(uint32_t h) {
  uint32_t i = (h - HSYNC0) / 4;
  return h >= HSYNC0 && i < MAXOBJ && !((h - HSYNC0) & 3) && objs[i].type != O_FREE ? &objs[i] : 0;
}
#define NAME(a) ((a) ? P(a) : 0)
static void k_CreateEventA(Cpu *c) { // (security, manual reset, initial state, name)
  int existed;
  uint32_t h = obj_new(O_EVENT, NAME(ARG(3)), &existed);
  if (!existed) { obj_at(h)->manual = ARG(1) != 0; obj_at(h)->signaled = ARG(2) != 0; }
  last_error = existed ? 183 : 0;
  RET(4, h);
}
static void k_CreateMutexA(Cpu *c) { // (security, initially owned, name)
  int existed;
  uint32_t h = obj_new(O_MUTEX, NAME(ARG(2)), &existed);
  if (!existed && ARG(1)) { obj_at(h)->owner = cur->id; obj_at(h)->count = 1; }
  last_error = existed ? 183 : 0;
  RET(3, h);
}
static void k_CreateSemaphoreA(Cpu *c) { // (security, initial count, maximum, name)
  int existed;
  uint32_t h = obj_new(O_SEM, NAME(ARG(3)), &existed);
  if (!existed) { obj_at(h)->count = ARG(1); obj_at(h)->max = ARG(2); }
  last_error = existed ? 183 : 0;
  RET(4, h);
}
static void k_SetEvent(Cpu *c) { Obj *o = obj_at(ARG(0)); if (o) { o->signaled = 1; changed(); } RET(1, o != 0); }
static void k_ResetEvent(Cpu *c) { Obj *o = obj_at(ARG(0)); if (o) o->signaled = 0; RET(1, o != 0); }
static void k_PulseEvent(Cpu *c) { Obj *o = obj_at(ARG(0)); if (o) { o->signaled = 0; changed(); } RET(1, o != 0); }
static void k_ReleaseMutex(Cpu *c) {
  Obj *o = obj_at(ARG(0));
  if (!o || o->type != O_MUTEX || o->owner != cur->id) { last_error = 288; RET(1, 0); }
  if (!--o->count) { o->owner = 0; changed(); }
  RET(1, 1);
}
static void k_ReleaseSemaphore(Cpu *c) { // (handle, release count, previous count*)
  Obj *o = obj_at(ARG(0));
  if (!o || o->type != O_SEM || o->count + ARG(1) > o->max) { last_error = 298; RET(3, 0); }
  if (ARG(2)) w32(ARG(2), o->count);
  o->count += ARG(1);
  changed();
  RET(3, 1);
}

// ---- waiting -------------------------------------------------------------------------------------------------
static int ready(uint32_t h) {
  Obj *o = obj_at(h);
  if (!o) return 1; // not one of ours (a process or file handle): never blocks
  switch (o->type) {
    case O_EVENT: return o->signaled;
    case O_MUTEX: return !o->owner || o->owner == cur->id;
    case O_SEM: return o->count > 0;
    case O_THREAD: return o->thread->finished;
  }
  return 1;
}
static void take(uint32_t h) {
  Obj *o = obj_at(h);
  if (!o) return;
  if (o->type == O_EVENT && !o->manual) o->signaled = 0;
  if (o->type == O_MUTEX) { o->owner = cur->id; o->count++; }
  if (o->type == O_SEM) o->count--;
}
static uint32_t wait_for(uint32_t n, const uint32_t *h, int all, uint32_t ms) {
  struct timespec ts;
  if (ms != INFINITE) deadline_after(&ts, ms);
  for (;;) {
    uint32_t nready = 0, first = n;
    for (uint32_t i = 0; i < n; i++)
      if (ready(h[i])) { nready++; if (first == n) first = i; }
    if (all && nready == n) { for (uint32_t i = 0; i < n; i++) take(h[i]); return 0; }
    if (!all && nready) { take(h[first]); return first; }
    if (!ms) return WAIT_TIMEOUT;
    if (!sleep_until_change(ms == INFINITE ? 0 : &ts)) ms = 0; // one last look, then time out
  }
}
static void k_WaitForSingleObject(Cpu *c) { uint32_t h = ARG(0); RET(2, wait_for(1, &h, 0, ARG(1))); }
static void k_WaitForMultipleObjects(Cpu *c) { // (count, handles, wait for all, milliseconds)
  uint32_t h[64], n = ARG(0) < 64 ? ARG(0) : 64;
  for (uint32_t i = 0; i < n; i++) h[i] = r32(ARG(1) + 4 * i);
  RET(4, wait_for(n, h, ARG(2) != 0, ARG(3)));
}
static void k_Sleep(Cpu *c) {
  uint32_t ms = ARG(0);
  if (!ms) { yield_hook(); RET(1, 0); }
  baton_give();
  usleep(ms * 1000u);
  baton_take();
  RET(1, 0);
}

// ---- threads -------------------------------------------------------------------------------------------------
#define GUEST_STACK 0x00100000u
static void thread_end(Thread *t, uint32_t code) {
  t->exit_code = code;
  t->finished = 1;
  live_threads--;
  changed();
  baton_give();
}
static void *thread_main(void *arg) {
  Thread *t = arg;
  cur = t;
  baton_take();
  if (rt_trace || getenv("MP2_THREADLOG")) fprintf(stderr, "thread %u starts at %08x(%x)\n", t->id, t->start, t->param);
  uint32_t code = rt_guest_call(t->c, t->start, 1, &t->param);
  if (rt_trace || getenv("MP2_THREADLOG")) fprintf(stderr, "thread %u returned %x\n", t->id, code);
  thread_end(t, code);
  return 0;
}
static void k_CreateThread(Cpu *c) { // (security, stack size, start, parameter, flags, id*)
  int existed;
  uint32_t h = obj_new(O_THREAD, 0, &existed);
  Thread *t = calloc(1, sizeof *t);
  obj_at(h)->thread = t;
  t->c = &t->cpu;
  t->id = next_tid++;
  t->start = ARG(2);
  t->param = ARG(3);
  t->suspended = (ARG(4) & 4) != 0; // CREATE_SUSPENDED
  t->stack = g_alloc(GUEST_STACK, 0);
  t->teb = g_alloc(0x1000, 1);
  t->cpu.esp = t->stack + GUEST_STACK - 16;
  t->cpu.fcw = 0x27F;
  t->cpu.fs_base = t->teb;
  w32(t->teb, 0xFFFFFFFFu); // end of the exception handler chain
  w32(t->teb + 4, t->stack + GUEST_STACK);
  w32(t->teb + 8, t->stack);
  w32(t->teb + 0x18, t->teb);
  w32(t->teb + 0x24, t->id);
  w32(t->teb + 0x30, r32(main_thread.c->fs_base + 0x30));
  if (ARG(5)) w32(ARG(5), t->id);
  live_threads++;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 64u << 20); // translated code nests host calls as deep as the game nests its own
  if (pthread_create(&t->host, &attr, thread_main, t)) rt_trap(c, r32(c->esp), "CreateThread: the host refused a new thread");
  pthread_detach(t->host);
  if (rt_trace) fprintf(stderr, "  thread %u created%s\n", t->id, t->suspended ? " (suspended)" : "");
  RET(6, h);
}
static Thread *thread_of(uint32_t h) {
  if (h == 0xFFFFFFFEu) return cur;
  Obj *o = obj_at(h);
  return o && o->type == O_THREAD ? o->thread : 0;
}
static void k_ResumeThread(Cpu *c) {
  Thread *t = thread_of(ARG(0));
  if (!t) RET(1, 0xFFFFFFFFu);
  uint32_t old = (uint32_t)t->suspended;
  if (t->suspended && !--t->suspended) changed();
  RET(1, old);
}
static void k_SuspendThread(Cpu *c) {
  Thread *t = thread_of(ARG(0));
  if (!t) RET(1, 0xFFFFFFFFu);
  uint32_t old = (uint32_t)t->suspended++;
  c->eax = old;
  c->esp += 8;
  if (t == cur) { baton_give(); baton_take(); } // suspending itself: stops here until another thread resumes it
}
static void k_ExitThread(Cpu *c) {
  if (cur == &main_thread) exit((int)ARG(0));
  thread_end(cur, ARG(0));
  pthread_exit(0);
}
static void k_GetExitCodeThread(Cpu *c) {
  Thread *t = thread_of(ARG(0));
  if (!t) RET(2, 0);
  w32(ARG(1), t->finished ? t->exit_code : 259); // STILL_ACTIVE
  RET(2, 1);
}
static void k_GetCurrentThreadId(Cpu *c) { RET(0, cur->id); }
static void k_SwitchToThread(Cpu *c) { yield_hook(); RET(0, 1); }

// CloseHandle for the handles made here. A thread keeps running after its handle is closed.
int threads_close_handle(uint32_t h) {
  Obj *o = obj_at(h);
  if (!o) return 0;
  if (o->type != O_THREAD) o->type = O_FREE; // thread records stay: the thread itself still uses them
  return 1;
}

static const struct { const char *name; HostFn fn; } fns[] = {
  {"kernel32.dll!TlsAlloc", k_TlsAlloc}, {"kernel32.dll!TlsFree", k_TlsFree}, {"kernel32.dll!TlsGetValue", k_TlsGetValue},
  {"kernel32.dll!TlsSetValue", k_TlsSetValue}, {"kernel32.dll!InitializeCriticalSection", k_InitializeCriticalSection},
  {"kernel32.dll!InitializeCriticalSectionAndSpinCount", k_InitializeCriticalSectionAndSpinCount},
  {"kernel32.dll!DeleteCriticalSection", k_DeleteCriticalSection}, {"kernel32.dll!EnterCriticalSection", k_EnterCriticalSection},
  {"kernel32.dll!TryEnterCriticalSection", k_TryEnterCriticalSection}, {"kernel32.dll!LeaveCriticalSection", k_LeaveCriticalSection},
  {"kernel32.dll!CreateEventA", k_CreateEventA}, {"kernel32.dll!CreateMutexA", k_CreateMutexA},
  {"kernel32.dll!CreateSemaphoreA", k_CreateSemaphoreA}, {"kernel32.dll!SetEvent", k_SetEvent}, {"kernel32.dll!ResetEvent", k_ResetEvent},
  {"kernel32.dll!PulseEvent", k_PulseEvent}, {"kernel32.dll!ReleaseMutex", k_ReleaseMutex},
  {"kernel32.dll!ReleaseSemaphore", k_ReleaseSemaphore}, {"kernel32.dll!WaitForSingleObject", k_WaitForSingleObject},
  {"kernel32.dll!WaitForMultipleObjects", k_WaitForMultipleObjects}, {"kernel32.dll!Sleep", k_Sleep},
  {"kernel32.dll!CreateThread", k_CreateThread}, {"kernel32.dll!ResumeThread", k_ResumeThread}, {"kernel32.dll!SuspendThread", k_SuspendThread}, {"kernel32.dll!ExitThread", k_ExitThread},
  {"kernel32.dll!GetExitCodeThread", k_GetExitCodeThread}, {"kernel32.dll!GetCurrentThreadId", k_GetCurrentThreadId},
  {"kernel32.dll!SwitchToThread", k_SwitchToThread},
};

// Called last in win32_init, by the thread that will run the game's entry point.
void threads_init(Cpu *main_cpu) {
  for (unsigned i = 0; i < sizeof fns / sizeof *fns; i++) rt_host_register(fns[i].name, fns[i].fn);
  main_thread.c = main_cpu;
  main_thread.id = 1;
  cur = &main_thread;
  rt_yield = yield_hook;
  baton_take();
}
