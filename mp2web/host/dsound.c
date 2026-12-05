// DirectSound as the game sees it: one device, sound buffers the game fills itself, and a small mixer that turns
// whatever is playing into one stereo stream for the host (SDL audio, which is Web Audio in the browser).
// The sound data stays in guest memory, exactly as the game wrote it. EAX is reported as absent.
#include "win32.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

#define DS_OK 0u
#define E_NOINTERFACE 0x80004002u
#define OUT_RATE 44100
#define MAXV 512

typedef struct Voice {
  int used, refs, primary, playing, looping, has3d, mode; // mode: 0 normal, 1 head relative, 2 off
  uint32_t obj, obj3d, mem, bytes, block, channels, bits, rate, freq;
  int *memrefs;                // shared by duplicates of one buffer
  int32_t vol, pan;            // hundredths of a decibel
  double pos;                  // play position in sample frames
  float p[3], vel[3], mind, maxd;
} Voice;
static Voice voices[MAXV];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static float lpos[3], lfront[3] = {0, 0, 1}, ltop[3] = {0, 1, 0}, rolloff = 1, distfactor = 1;
static uint32_t the_dsound, the_listener, vt_buffer, vt_3d;
static int started;
static int sndlog = -1;

static float af(Cpu *c, int i) { uint32_t v = ARG(i); float f; memcpy(&f, &v, 4); return f; }
static void wf(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); w32(a, v); }
static float rf(uint32_t a) { uint32_t v = r32(a); float f; memcpy(&f, &v, 4); return f; }
#define LOG(...) do { if (sndlog < 0) sndlog = getenv("MP2_SNDLOG") != 0; if (sndlog) fprintf(stderr, __VA_ARGS__); } while (0)
static Voice *V(Cpu *c) { return &voices[r32(ARG(0) + 4)]; }

// ---- mixer ---------------------------------------------------------------------------------------------------
static float sample(const Voice *v, uint32_t i, uint32_t ch) {
  const uint8_t *p = MEM + v->mem + i * v->block + (ch < v->channels ? ch : 0) * (v->bits / 8);
  if (v->bits == 8) return ((int)p[0] - 128) / 128.0f;
  return (int16_t)(p[0] | p[1] << 8) / 32768.0f;
}
static void gains(const Voice *v, float *gl, float *gr) {
  float g = powf(10.0f, (float)v->vol / 2000.0f), l = 1, r = 1;
  if (v->pan < 0) r = powf(10.0f, (float)v->pan / 2000.0f);
  if (v->pan > 0) l = powf(10.0f, (float)-v->pan / 2000.0f);
  if (v->has3d && v->mode != 2) {
    float d[3] = {v->p[0], v->p[1], v->p[2]};
    if (v->mode == 0) for (int i = 0; i < 3; i++) d[i] -= lpos[i];
    float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    float right[3] = {ltop[1] * lfront[2] - ltop[2] * lfront[1], ltop[2] * lfront[0] - ltop[0] * lfront[2], ltop[0] * lfront[1] - ltop[1] * lfront[0]};
    float side = v->mode == 1 ? d[0] : d[0] * right[0] + d[1] * right[1] + d[2] * right[2];
    float mind = v->mind > 0.001f ? v->mind : 1, far = dist > v->maxd ? v->maxd : dist;
    if (far > mind) g *= mind / (mind + rolloff * (far - mind));
    float x = dist > 0.001f ? 0.8f * side / dist : 0; // -0.8 (left) .. 0.8 (right)
    l *= sqrtf(0.5f * (1 - x)) * 1.4142f; r *= sqrtf(0.5f * (1 + x)) * 1.4142f;
  }
  *gl = g * l; *gr = g * r;
}
static void mix(float *out, int frames) { // out 0: only move the play positions on
  if (out) memset(out, 0, sizeof(float) * 2 * (size_t)frames);
  pthread_mutex_lock(&lock);
  for (int k = 0; k < MAXV; k++) {
    Voice *v = &voices[k];
    if (!v->used || !v->playing || v->primary || !v->mem || !v->block) continue;
    uint32_t n = v->bytes / v->block;
    if (!n) continue;
    float gl, gr;
    gains(v, &gl, &gr);
    double step = (double)v->freq / OUT_RATE;
    for (int i = 0; i < frames; i++) {
      if (v->pos >= n) {
        if (!v->looping) { v->playing = 0; v->pos = 0; break; }
        v->pos = fmod(v->pos, n);
      }
      if (!out) { v->pos += step; continue; }
      uint32_t a = (uint32_t)v->pos, b = a + 1 < n ? a + 1 : (v->looping ? 0 : a);
      float t = (float)(v->pos - a);
      float sl = sample(v, a, 0) * (1 - t) + sample(v, b, 0) * t;
      float sr = v->channels > 1 ? sample(v, a, 1) * (1 - t) + sample(v, b, 1) * t : sl;
      out[2 * i] += sl * gl * 0.6f; out[2 * i + 1] += sr * gr * 0.6f; // headroom: many sounds play at once
      v->pos += step;
    }
  }
  pthread_mutex_unlock(&lock);
}
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static _Atomic double last_feed;   // when the host last asked for sound
// A browser plays no sound before the first click, and a machine may have no sound device at all. The game times
// cutscenes by its sounds, so when nobody is listening the sounds still have to run, silently, by the clock.
static void run_silent(void) {
  static double last;
  double t = now_s();
  if (t - last_feed < 0.3) { last = t; return; }
  if (last == 0 || t - last > 1) last = t - 0.02;
  int frames = (int)((t - last) * OUT_RATE);
  if (frames > 0) { mix(0, frames); last += (double)frames / OUT_RATE; }
}
static void SDLCALL feed(void *ud, SDL_AudioStream *s, int additional, int total) {
  (void)ud; (void)total;
  last_feed = now_s();
  static float buf[2 * 2048];
  int frames = additional / (int)(2 * sizeof(float));
  while (frames > 0) {
    int n = frames > 2048 ? 2048 : frames;
    mix(buf, n);
    for (int i = 0; i < 2 * n; i++) buf[i] = buf[i] > 1 ? 1 : buf[i] < -1 ? -1 : buf[i];
    { static FILE *dump; static int tried; // MP2_SNDDUMP=<file>: the mixed output as raw 32-bit float stereo, for checking
      if (!tried) { tried = 1; if (getenv("MP2_SNDDUMP")) dump = fopen(getenv("MP2_SNDDUMP"), "wb"); }
      if (dump) fwrite(buf, sizeof(float), (size_t)(2 * n), dump); }
    if (sndlog > 0) { // MP2_SNDLOG: the loudest sample of every five seconds or so
      static float peak; static int count;
      for (int i = 0; i < 2 * n; i++) if (fabsf(buf[i]) > peak) peak = fabsf(buf[i]);
      if ((count += n) >= 5 * OUT_RATE) { fprintf(stderr, "sound: peak level %.3f\n", peak); peak = 0; count = 0; }
    }
    SDL_PutAudioStreamData(s, buf, n * (int)(2 * sizeof(float)));
    frames -= n;
  }
}
// Called by the drawing back end once SDL is up, on the thread that owns SDL.
void snd_start(void) {
  if (started || getenv("MP2_NOSOUND")) return;
  started = 1;
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { fprintf(stderr, "sound: no audio: %s\n", SDL_GetError()); return; }
  SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, OUT_RATE};
  SDL_AudioStream *s = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, 0);
  if (!s) { fprintf(stderr, "sound: no output device: %s\n", SDL_GetError()); return; }
  SDL_ResumeAudioStreamDevice(s);
  fprintf(stderr, "sound: output started\n");
}

// ---- buffers -------------------------------------------------------------------------------------------------
static void b_AddRef(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_AddRef", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(1, ++V(c)->refs); }
static void b_Release(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_Release", ARG(0), ARG(1), ARG(2), r32(c->esp));
  Voice *v = V(c);
  int left = --v->refs;
  if (left <= 0 && !v->primary) {
    pthread_mutex_lock(&lock);
    v->used = 0; v->playing = 0;
    pthread_mutex_unlock(&lock);
    if (v->memrefs && --*v->memrefs == 0) { g_free(v->mem); free(v->memrefs); }
    if (v->obj3d) g_free(v->obj3d);
    g_free(v->obj);
  }
  RET(1, left < 0 ? 0 : left);
}
static uint32_t make_3d(Voice *v);
static void b_QueryInterface(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_QueryInterface", ARG(0), ARG(1), ARG(2), r32(c->esp)); // (this, iid, out): this is a buffer or its 3D side
  Voice *v = V(c);
  uint32_t iid = r32(ARG(1)), out = ARG(2), r = 0;
  if (iid == 0x279AFA85u || iid == 0x6825A449u || iid == 0) r = v->obj;        // IDirectSoundBuffer, IDirectSoundBuffer8
  else if (iid == 0x279AFA86u && !v->primary) r = make_3d(v);                   // IDirectSound3DBuffer
  else if (iid == 0x279AFA84u) r = the_listener;                                // IDirectSound3DListener
  w32(out, r);
  if (!r) RET(3, E_NOINTERFACE);                                                // IKsPropertySet (EAX), notifications
  if (r != the_listener) v->refs++;
  RET(3, DS_OK);
}
static void b_GetCaps(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_GetCaps", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); uint32_t o = ARG(1); w32(o + 4, 0x000100E8 | (v->has3d ? 0x10 : 0)); w32(o + 8, v->bytes); w32(o + 12, 0); w32(o + 16, 0); RET(2, DS_OK); }
static void b_GetCurrentPosition(Cpu *c) {
  run_silent(); LOG("snd %s %x %x %x from %x\n", "b_GetCurrentPosition", ARG(0), ARG(1), ARG(2), r32(c->esp));
  Voice *v = V(c);
  uint32_t play = v->block ? (uint32_t)v->pos * v->block : 0;
  if (v->bytes) play %= v->bytes;
  if (ARG(1)) w32(ARG(1), play);
  if (ARG(2)) w32(ARG(2), v->bytes ? (play + v->block * (v->freq / 50)) % v->bytes : 0); // write cursor: 20 ms ahead
  RET(3, DS_OK);
}
static void b_GetFormat(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_GetFormat", ARG(0), ARG(1), ARG(2), r32(c->esp));
  Voice *v = V(c);
  uint32_t o = ARG(1), size = ARG(2);
  uint8_t f[18] = {1, 0, (uint8_t)v->channels, 0};
  uint32_t rate = v->rate, avg = v->rate * v->block;
  memcpy(f + 4, &rate, 4); memcpy(f + 8, &avg, 4);
  f[12] = (uint8_t)v->block; f[14] = (uint8_t)v->bits;
  if (o) memcpy(MEM + o, f, size < 18 ? size : 18);
  if (ARG(3)) w32(ARG(3), 18);
  RET(4, DS_OK);
}
static void b_GetVolume(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_GetVolume", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), (uint32_t)V(c)->vol); RET(2, DS_OK); }
static void b_GetPan(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_GetPan", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), (uint32_t)V(c)->pan); RET(2, DS_OK); }
static void b_GetFrequency(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_GetFrequency", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), V(c)->freq); RET(2, DS_OK); }
static void b_GetStatus(Cpu *c) {
  run_silent(); LOG("snd %s %x %x %x from %x\n", "b_GetStatus", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); w32(ARG(1), v->playing ? 1u | (v->looping ? 4u : 0) : 0); RET(2, DS_OK); }
static void b_Initialize(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_Initialize", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(3, DS_OK); }
static void b_Lock(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_Lock", ARG(0), ARG(1), ARG(2), r32(c->esp)); // (this, offset, bytes, ptr1, bytes1, ptr2, bytes2, flags)
  Voice *v = V(c);
  uint32_t ofs = ARG(1), n = ARG(2), flags = ARG(7);
  if (!v->mem || !v->bytes) RET(8, 0x80070057);
  if (flags & 1) ofs = (uint32_t)v->pos * v->block; // from the write cursor
  if (flags & 2) n = v->bytes;                      // the entire buffer
  ofs %= v->bytes;
  if (n > v->bytes) n = v->bytes;
  uint32_t first = n < v->bytes - ofs ? n : v->bytes - ofs;
  w32(ARG(3), v->mem + ofs); w32(ARG(4), first);
  if (ARG(5)) w32(ARG(5), n > first ? v->mem : 0);
  if (ARG(6)) w32(ARG(6), n - first);
  RET(8, DS_OK);
}
static void b_Play(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_Play", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); { static int logged; if (logged < 12 && ++logged) fprintf(stderr, "sound: play %u bytes, loop %u, volume %d\n", v->bytes, ARG(3) & 1, v->vol); } pthread_mutex_lock(&lock); v->looping = ARG(3) & 1; v->playing = 1; pthread_mutex_unlock(&lock); RET(4, DS_OK); }
static void b_SetCurrentPosition(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_SetCurrentPosition", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); pthread_mutex_lock(&lock); v->pos = v->block ? ARG(1) / v->block : 0; pthread_mutex_unlock(&lock); RET(2, DS_OK); }
static void b_SetFormat(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_SetFormat", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(2, DS_OK); } // the primary buffer's format: the mixer has its own
static void b_SetVolume(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_SetVolume", ARG(0), ARG(1), ARG(2), r32(c->esp)); V(c)->vol = (int32_t)ARG(1); RET(2, DS_OK); }
static void b_SetPan(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_SetPan", ARG(0), ARG(1), ARG(2), r32(c->esp)); V(c)->pan = (int32_t)ARG(1); RET(2, DS_OK); }
static void b_SetFrequency(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_SetFrequency", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); v->freq = ARG(1) ? ARG(1) : v->rate; RET(2, DS_OK); }
static void b_Stop(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_Stop", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); pthread_mutex_lock(&lock); v->playing = 0; pthread_mutex_unlock(&lock); RET(1, DS_OK); }
static void b_Unlock(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_Unlock", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(5, DS_OK); }
static void b_Restore(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "b_Restore", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(1, DS_OK); }

// ---- the 3D side of a buffer ---------------------------------------------------------------------------------
static void t_GetAllParameters(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetAllParameters", ARG(0), ARG(1), ARG(2), r32(c->esp));
  Voice *v = V(c); uint32_t o = ARG(1);
  for (int i = 0; i < 3; i++) { wf(o + 4 + 4 * i, v->p[i]); wf(o + 16 + 4 * i, v->vel[i]); wf(o + 36 + 4 * i, i == 2); }
  w32(o + 28, 360); w32(o + 32, 360); w32(o + 48, 0); wf(o + 52, v->mind); wf(o + 56, v->maxd); w32(o + 60, (uint32_t)v->mode);
  RET(2, DS_OK);
}
static void t_GetConeAngles(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetConeAngles", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), 360); w32(ARG(2), 360); RET(3, DS_OK); }
static void t_GetConeOrientation(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetConeOrientation", ARG(0), ARG(1), ARG(2), r32(c->esp)); wf(ARG(1), 0); wf(ARG(1) + 4, 0); wf(ARG(1) + 8, 1); RET(2, DS_OK); }
static void t_GetConeOutsideVolume(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetConeOutsideVolume", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), 0); RET(2, DS_OK); }
static void t_GetMaxDistance(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetMaxDistance", ARG(0), ARG(1), ARG(2), r32(c->esp)); wf(ARG(1), V(c)->maxd); RET(2, DS_OK); }
static void t_GetMinDistance(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetMinDistance", ARG(0), ARG(1), ARG(2), r32(c->esp)); wf(ARG(1), V(c)->mind); RET(2, DS_OK); }
static void t_GetMode(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetMode", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), (uint32_t)V(c)->mode); RET(2, DS_OK); }
static void t_GetPosition(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetPosition", ARG(0), ARG(1), ARG(2), r32(c->esp)); for (int i = 0; i < 3; i++) wf(ARG(1) + 4 * (uint32_t)i, V(c)->p[i]); RET(2, DS_OK); }
static void t_GetVelocity(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_GetVelocity", ARG(0), ARG(1), ARG(2), r32(c->esp)); for (int i = 0; i < 3; i++) wf(ARG(1) + 4 * (uint32_t)i, V(c)->vel[i]); RET(2, DS_OK); }
static void t_SetAllParameters(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetAllParameters", ARG(0), ARG(1), ARG(2), r32(c->esp));
  Voice *v = V(c); uint32_t o = ARG(1);
  for (int i = 0; i < 3; i++) { v->p[i] = rf(o + 4 + 4 * (uint32_t)i); v->vel[i] = rf(o + 16 + 4 * (uint32_t)i); }
  v->mind = rf(o + 52); v->maxd = rf(o + 56); v->mode = (int)r32(o + 60);
  RET(3, DS_OK);
}
static void t_SetConeAngles(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetConeAngles", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(4, DS_OK); }
static void t_SetConeOrientation(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetConeOrientation", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(5, DS_OK); }
static void t_SetConeOutsideVolume(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetConeOutsideVolume", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(3, DS_OK); }
static void t_SetMaxDistance(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetMaxDistance", ARG(0), ARG(1), ARG(2), r32(c->esp)); V(c)->maxd = af(c, 1); RET(3, DS_OK); }
static void t_SetMinDistance(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetMinDistance", ARG(0), ARG(1), ARG(2), r32(c->esp)); V(c)->mind = af(c, 1); RET(3, DS_OK); }
static void t_SetMode(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetMode", ARG(0), ARG(1), ARG(2), r32(c->esp)); V(c)->mode = (int)ARG(1); RET(3, DS_OK); }
static void t_SetPosition(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetPosition", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); v->p[0] = af(c, 1); v->p[1] = af(c, 2); v->p[2] = af(c, 3); RET(5, DS_OK); }
static void t_SetVelocity(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "t_SetVelocity", ARG(0), ARG(1), ARG(2), r32(c->esp)); Voice *v = V(c); v->vel[0] = af(c, 1); v->vel[1] = af(c, 2); v->vel[2] = af(c, 3); RET(5, DS_OK); }
static uint32_t make_3d(Voice *v) {
  if (!vt_3d) {
    static const char *const names[21] = {"QueryInterface", "AddRef", "Release", "GetAllParameters", "GetConeAngles", "GetConeOrientation", "GetConeOutsideVolume", "GetMaxDistance", "GetMinDistance", "GetMode", "GetPosition", "GetVelocity", "SetAllParameters", "SetConeAngles", "SetConeOrientation", "SetConeOutsideVolume", "SetMaxDistance", "SetMinDistance", "SetMode", "SetPosition", "SetVelocity"};
    static HostFn m[21] = {b_QueryInterface, b_AddRef, b_Release, t_GetAllParameters, t_GetConeAngles, t_GetConeOrientation, t_GetConeOutsideVolume, t_GetMaxDistance, t_GetMinDistance, t_GetMode, t_GetPosition, t_GetVelocity, t_SetAllParameters, t_SetConeAngles, t_SetConeOrientation, t_SetConeOutsideVolume, t_SetMaxDistance, t_SetMinDistance, t_SetMode, t_SetPosition, t_SetVelocity};
    vt_3d = com_vtable("IDirectSound3DBuffer", names, m, 21);
  }
  if (!v->obj3d) { v->obj3d = com_new(vt_3d, 4); w32(v->obj3d + 4, (uint32_t)(v - voices)); }
  v->has3d = 1;
  return v->obj3d;
}

// ---- the listener --------------------------------------------------------------------------------------------
static void u_AddRef(Cpu *c) { RET(1, 2); }
static void u_Release(Cpu *c) { RET(1, 1); }
static void l_QueryInterface(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_QueryInterface", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(2), ARG(0)); RET(3, DS_OK); }
static void l_GetAllParameters(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_GetAllParameters", ARG(0), ARG(1), ARG(2), r32(c->esp));
  uint32_t o = ARG(1);
  for (uint32_t i = 0; i < 3; i++) { wf(o + 4 + 4 * i, lpos[i]); wf(o + 16 + 4 * i, 0); wf(o + 28 + 4 * i, lfront[i]); wf(o + 40 + 4 * i, ltop[i]); }
  wf(o + 52, distfactor); wf(o + 56, rolloff); wf(o + 60, 1);
  RET(2, DS_OK);
}
static void l_GetFloat(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_GetFloat", ARG(0), ARG(1), ARG(2), r32(c->esp)); wf(ARG(1), 1); RET(2, DS_OK); }
static void l_GetOrientation(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_GetOrientation", ARG(0), ARG(1), ARG(2), r32(c->esp)); for (uint32_t i = 0; i < 3; i++) { wf(ARG(1) + 4 * i, lfront[i]); wf(ARG(2) + 4 * i, ltop[i]); } RET(3, DS_OK); }
static void l_GetPosition(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_GetPosition", ARG(0), ARG(1), ARG(2), r32(c->esp)); for (uint32_t i = 0; i < 3; i++) wf(ARG(1) + 4 * i, lpos[i]); RET(2, DS_OK); }
static void l_GetVelocity(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_GetVelocity", ARG(0), ARG(1), ARG(2), r32(c->esp)); for (uint32_t i = 0; i < 3; i++) wf(ARG(1) + 4 * i, 0); RET(2, DS_OK); }
static void l_SetAllParameters(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_SetAllParameters", ARG(0), ARG(1), ARG(2), r32(c->esp));
  uint32_t o = ARG(1);
  for (uint32_t i = 0; i < 3; i++) { lpos[i] = rf(o + 4 + 4 * i); lfront[i] = rf(o + 28 + 4 * i); ltop[i] = rf(o + 40 + 4 * i); }
  distfactor = rf(o + 52); rolloff = rf(o + 56);
  RET(3, DS_OK);
}
static void l_SetDistanceFactor(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_SetDistanceFactor", ARG(0), ARG(1), ARG(2), r32(c->esp)); distfactor = af(c, 1); RET(3, DS_OK); }
static void l_SetDopplerFactor(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_SetDopplerFactor", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(3, DS_OK); }
static void l_SetOrientation(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_SetOrientation", ARG(0), ARG(1), ARG(2), r32(c->esp)); for (int i = 0; i < 3; i++) { lfront[i] = af(c, 1 + i); ltop[i] = af(c, 4 + i); } RET(8, DS_OK); }
static void l_SetPosition(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_SetPosition", ARG(0), ARG(1), ARG(2), r32(c->esp)); for (int i = 0; i < 3; i++) lpos[i] = af(c, 1 + i); RET(5, DS_OK); }
static void l_SetRolloffFactor(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_SetRolloffFactor", ARG(0), ARG(1), ARG(2), r32(c->esp)); rolloff = af(c, 1); RET(3, DS_OK); }
static void l_SetVelocity(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "l_SetVelocity", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(5, DS_OK); }
static void l_Commit(Cpu *c) {
  run_silent(); LOG("snd %s %x %x %x from %x\n", "l_Commit", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(1, DS_OK); }

// ---- the device ----------------------------------------------------------------------------------------------
static Voice *new_voice(void) {
  if (!vt_buffer) {
    static const char *const names[24] = {"QueryInterface", "AddRef", "Release", "GetCaps", "GetCurrentPosition", "GetFormat", "GetVolume", "GetPan", "GetFrequency", "GetStatus", "Initialize", "Lock", "Play", "SetCurrentPosition", "SetFormat", "SetVolume", "SetPan", "SetFrequency", "Stop", "Unlock", "Restore", "SetFX", "AcquireResources", "GetObjectInPath"};
    static HostFn m[24] = {b_QueryInterface, b_AddRef, b_Release, b_GetCaps, b_GetCurrentPosition, b_GetFormat, b_GetVolume, b_GetPan, b_GetFrequency, b_GetStatus, b_Initialize, b_Lock, b_Play, b_SetCurrentPosition, b_SetFormat, b_SetVolume, b_SetPan, b_SetFrequency, b_Stop, b_Unlock, b_Restore};
    vt_buffer = com_vtable("IDirectSoundBuffer", names, m, 24);
  }
  for (int i = 1; i < MAXV; i++) if (!voices[i].used) {
    Voice *v = &voices[i];
    memset(v, 0, sizeof *v);
    v->refs = 1; v->mind = 1; v->maxd = 1e9f;
    v->obj = com_new(vt_buffer, 4);
    w32(v->obj + 4, (uint32_t)i);
    return v;
  }
  return 0;
}
static void s_QueryInterface(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_QueryInterface", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(2), ARG(0)); RET(3, DS_OK); }
static void s_CreateSoundBuffer(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_CreateSoundBuffer", ARG(0), ARG(1), ARG(2), r32(c->esp)); // (this, DSBUFFERDESC*, out, outer)
  uint32_t d = ARG(1), flags = r32(d + 4), fmt = r32(d + 16);
  Voice *v = new_voice();
  if (!v) RET(4, 0x8007000E);
  v->primary = flags & 1;
  v->channels = 2; v->bits = 16; v->rate = OUT_RATE;
  if (fmt) { v->channels = r16(fmt + 2); v->rate = r32(fmt + 4); v->bits = r16(fmt + 14); }
  v->block = v->channels * v->bits / 8; v->freq = v->rate;
  if (!v->primary) {
    v->bytes = r32(d + 8);
    v->mem = g_alloc(v->bytes + 16, 0);
    memset(MEM + v->mem, v->bits == 8 ? 0x80 : 0, v->bytes + 16);
    v->memrefs = malloc(sizeof(int)); *v->memrefs = 1;
    v->has3d = (flags & 0x10) != 0;
  }
  static int logged;
  if (logged < 12 && ++logged) fprintf(stderr, "sound: buffer %u bytes, %u Hz, %u channels, %u bits, flags %x\n", v->bytes, v->rate, v->channels, v->bits, flags);
  pthread_mutex_lock(&lock); v->used = 1; pthread_mutex_unlock(&lock);
  w32(ARG(2), v->obj);
  RET(4, DS_OK);
}
static void s_GetCaps(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_GetCaps", ARG(0), ARG(1), ARG(2), r32(c->esp)); // DSCAPS: a software device with room for many buffers
  uint32_t o = ARG(1), size = r32(o);
  memset(MEM + o + 4, 0, size > 4 && size <= 96 ? size - 4 : 92);
  w32(o + 4, 0x00000F5F); w32(o + 8, 100); w32(o + 12, 200000); w32(o + 16, 1);
  if (size >= 96) { for (uint32_t i = 20; i <= 64; i += 4) w32(o + i, 64); w32(o + 68, 64u << 20); w32(o + 72, 64u << 20); w32(o + 76, 64u << 20); } // mixing and 3D buffers, memory
  RET(2, DS_OK);
}
static void s_DuplicateSoundBuffer(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_DuplicateSoundBuffer", ARG(0), ARG(1), ARG(2), r32(c->esp)); // (this, original, out): a second player of the same sound data
  Voice *src = &voices[r32(ARG(1) + 4)], *v = new_voice();
  if (!v) RET(3, 0x8007000E);
  uint32_t obj = v->obj;
  *v = *src;
  v->obj = obj; v->obj3d = 0; v->refs = 1; v->playing = 0; v->pos = 0;
  if (v->memrefs) ++*v->memrefs;
  pthread_mutex_lock(&lock); v->used = 1; pthread_mutex_unlock(&lock);
  w32(ARG(2), v->obj);
  RET(3, DS_OK);
}
static void s_SetCooperativeLevel(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_SetCooperativeLevel", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(3, DS_OK); }
static void s_Compact(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_Compact", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(1, DS_OK); }
static void s_GetSpeakerConfig(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_GetSpeakerConfig", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), 4); RET(2, DS_OK); } // stereo
static void s_SetSpeakerConfig(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_SetSpeakerConfig", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(2, DS_OK); }
static void s_Initialize(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_Initialize", ARG(0), ARG(1), ARG(2), r32(c->esp)); RET(2, DS_OK); }
static void s_VerifyCertification(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "s_VerifyCertification", ARG(0), ARG(1), ARG(2), r32(c->esp)); w32(ARG(1), 0); RET(2, DS_OK); }

static uint32_t dsound(void) {
  if (!the_dsound) {
    static const char *const names[12] = {"QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps", "DuplicateSoundBuffer", "SetCooperativeLevel", "Compact", "GetSpeakerConfig", "SetSpeakerConfig", "Initialize", "VerifyCertification"};
    static HostFn m[12] = {s_QueryInterface, u_AddRef, u_Release, s_CreateSoundBuffer, s_GetCaps, s_DuplicateSoundBuffer, s_SetCooperativeLevel, s_Compact, s_GetSpeakerConfig, s_SetSpeakerConfig, s_Initialize, s_VerifyCertification};
    the_dsound = com_object("IDirectSound", names, m, 12, 0);
    static const char *const lnames[18] = {"QueryInterface", "AddRef", "Release", "GetAllParameters", "GetDistanceFactor", "GetDopplerFactor", "GetOrientation", "GetPosition", "GetRolloffFactor", "GetVelocity", "SetAllParameters", "SetDistanceFactor", "SetDopplerFactor", "SetOrientation", "SetPosition", "SetRolloffFactor", "SetVelocity", "CommitDeferredSettings"};
    static HostFn lm[18] = {l_QueryInterface, u_AddRef, u_Release, l_GetAllParameters, l_GetFloat, l_GetFloat, l_GetOrientation, l_GetPosition, l_GetFloat, l_GetVelocity, l_SetAllParameters, l_SetDistanceFactor, l_SetDopplerFactor, l_SetOrientation, l_SetPosition, l_SetRolloffFactor, l_SetVelocity, l_Commit};
    the_listener = com_object("IDirectSound3DListener", lnames, lm, 18, 0);
    fprintf(stderr, "sound: DirectSound device created\n");
  }
  return the_dsound;
}
static void d_Enumerate(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "d_Enumerate", ARG(0), ARG(1), ARG(2), r32(c->esp)); // DirectSoundEnumerateA(callback, context): one device, the default one
  // As on Windows: first the default device with no GUID, then the real device with its own GUID.
  // The game takes a device without a GUID to be its silent "Null Audio Device".
  uint32_t args[4] = {0, g_strdup("Primary Sound Driver"), g_strdup(""), ARG(1)}, cb = ARG(0), ctx = ARG(1);
  if (rt_guest_call(c, cb, 4, args)) {
    static const uint8_t guid[16] = {0x4D, 0x50, 0x32, 0x57, 0x45, 0x42, 0x11, 0x4A, 0x90, 0x01, 0x4D, 0x50, 0x32, 0x57, 0x45, 0x42};
    uint32_t g = g_alloc(16, 0);
    memcpy(MEM + g, guid, 16);
    uint32_t args2[4] = {g, g_strdup("Browser Audio"), g_strdup("dsound.vxd"), ctx};
    rt_guest_call(c, cb, 4, args2);
  }
  RET(2, DS_OK);
}
static void d_CoCreateInstance(Cpu *c) { LOG("snd %s %x %x %x from %x\n", "d_CoCreateInstance", ARG(0), ARG(1), ARG(2), r32(c->esp)); // (clsid, outer, context, iid, out): only DirectSound exists
  uint32_t clsid = r32(ARG(0));
  if (clsid == 0x47D4D946u || clsid == 0x3901CC3Fu) { w32(ARG(4), dsound()); RET(5, DS_OK); }
  w32(ARG(4), 0);
  RET(5, 0x80040154); // class not registered
}
static void d_DirectSoundCreate(Cpu *c) { // (guid, out, outer): the video library finds this by name at run time
  LOG("snd %s %x %x from %x\n", "DirectSoundCreate", ARG(0), ARG(1), r32(c->esp));
  w32(ARG(1), dsound());
  RET(3, DS_OK);
}
void dsound_init(void) {
  rt_host_add("dsound.dll!DirectSoundCreate", d_DirectSoundCreate);
  rt_host_add("dsound.dll!DirectSoundCreate8", d_DirectSoundCreate);
  rt_host_register("dsound.dll!#2", d_Enumerate);
  rt_host_register("ole32.dll!CoCreateInstance", d_CoCreateInstance);
}
