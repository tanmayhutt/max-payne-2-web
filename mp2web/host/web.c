// Browser launcher. The game runs on its own thread, so it can loop and block as it does on Windows. Drawing and
// input belong to the page's main thread, which must return to the browser regularly or nothing is shown. So the
// game's drawing calls are handed over one at a time: the game thread posts a job and waits, the main thread runs it.
// The game thread keeps the baton while it waits, so nothing else touches guest memory during a job.
#include "win32.h"
#include "d3d8.h"
#include <emscripten.h>
#include <emscripten/atomic.h>
#include <emscripten/wasmfs.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

void gfxm_draw(const DrawCall *d);
void gfxm_clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t colour, float z, uint32_t stencil);
void gfxm_present(void);
void gfxm_resource_freed(int index);
void gfxm_read_front(uint8_t *dst, uint32_t w, uint32_t h, uint32_t pitch);
int game_main(int argc, char **argv);

enum { J_DRAW = 1, J_CLEAR, J_PRESENT, J_FREED, J_READ };
static struct { int kind, index; const DrawCall *d; uint32_t a[5]; float z; uint8_t *p; } job;
static _Atomic uint32_t job_state; // 0 none, 1 posted, 2 done

static void post(int kind) {
  job.kind = kind;
  atomic_store(&job_state, 1);
  for (unsigned spin = 0; atomic_load(&job_state) != 2; spin++)
    if (spin > 4000) emscripten_atomic_wait_u32(&job_state, 1, 2000000); // 2 ms at most, then look again
  atomic_store(&job_state, 0);
}
void gfx_draw(const DrawCall *d) { job.d = d; post(J_DRAW); }
void gfx_clear(uint32_t count, uint32_t rects, uint32_t flags, uint32_t colour, float z, uint32_t stencil) {
  job.a[0] = count; job.a[1] = rects; job.a[2] = flags; job.a[3] = colour; job.a[4] = stencil; job.z = z;
  post(J_CLEAR);
}
void gfx_present(void) { post(J_PRESENT); }
void gfx_resource_freed(int index) { job.index = index; post(J_FREED); }
void gfx_read_front(uint8_t *dst, uint32_t w, uint32_t h, uint32_t pitch) { job.p = dst; job.a[0] = w; job.a[1] = h; job.a[2] = pitch; post(J_READ); }

// Main thread: run the jobs of one frame, then return so the browser can show it and deliver input.
static void tick(void) {
  double last = emscripten_get_now(), entered = last;
  for (unsigned spin = 0;; spin++) {
    if (atomic_load(&job_state) == 1) {
      int kind = job.kind;
      if (kind == J_DRAW) gfxm_draw(job.d);
      else if (kind == J_CLEAR) gfxm_clear(job.a[0], job.a[1], job.a[2], job.a[3], job.z, job.a[4]);
      else if (kind == J_PRESENT) gfxm_present();
      else if (kind == J_READ) gfxm_read_front(job.p, job.a[0], job.a[1], job.a[2]);
      else gfxm_resource_freed(job.index);
      atomic_store(&job_state, 2);
      emscripten_atomic_notify(&job_state, 1);
      if (kind == J_PRESENT) return;
      last = emscripten_get_now();
      if (last - entered > 8) return; // a long run of jobs without a frame end: let the browser handle input and timers
      spin = 0;
    } else if ((spin & 1023) == 1023 && emscripten_get_now() - last > 2) return; // idle: the game is busy elsewhere
  }
}

static void *game_thread(void *arg) {
  (void)arg;
  if (wasmfs_create_directory("/opfs", 0777, wasmfs_create_opfs_backend())) { fprintf(stderr, "no browser storage (OPFS)\n"); exit(2); }
  struct stat st;
  if (stat("/opfs/game/maxpayne2.exe", &st)) { fprintf(stderr, "game files are not in browser storage yet\n"); exit(2); }
  char *argv[] = {"mp2", "/image.bin", 0};
  exit(game_main(2, argv));
}

int main(void) {
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 8u << 20);
  if (pthread_create(&t, &attr, game_thread, 0)) { fprintf(stderr, "cannot start the game thread\n"); return 1; }
  emscripten_set_main_loop(tick, 0, 0);
  emscripten_set_main_loop_timing(EM_TIMING_SETIMMEDIATE, 0);
  return 0;
}
