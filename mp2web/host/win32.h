#ifndef WIN32_H
#define WIN32_H
#include "rt.h"

// stdcall helpers for host functions: arguments on the guest stack, the callee pops them.
#define ARG(i) r32(c->esp + 4 + 4 * (i))
#define RET(n, v) do { c->eax = (uint32_t)(v); c->esp += 4 + 4 * (n); return; } while (0)
#define P(a) ((char *)MEM + (a))
extern uint32_t last_error;
#define ADAPTER_NAME "Browser WebGPU" // the display adapter the game sees; also its name for the video platform

void win32_init(void);
void files_init(void);
int win32_start_module(Cpu *c, const ModEnt *m); // entry points of its imports, then its own; once
void d3d8_init(void);
void window_init(void);
void dinput_init(void);
void dsound_init(void);
void snd_start(void); // start the sound output; called on the thread that owns SDL
void window_key(uint32_t vk, uint32_t scan, int down, uint32_t ch); // input from the host, as Windows messages
void window_mouse_move(int x, int y, int relative);
void window_mouse_button(int button, int down);
unsigned key_vk_of_scan(unsigned scan); // the host's key table: scan code (0x80 = extended) to virtual key, and back
unsigned key_scan_of_vk(unsigned vk);
unsigned key_char_of_vk(unsigned vk);  // the character a key types without shift, or 0
void input_key(uint8_t dik, int down);   // input from the host: DirectInput key code
void input_mouse_move(int dx, int dy, int dz);
void input_mouse_button(int button, int down);
void threads_init(Cpu *main_cpu);       // last: the caller becomes the game's main thread
int threads_close_handle(uint32_t h);   // 1 if the handle was an event, mutex, semaphore or thread
// A COM object in guest memory whose methods are host functions: `impl[i]` or, where that is 0, a trap that names the method.
uint32_t com_vtable(const char *iface, const char *const *methods, const HostFn *impl, int n);
uint32_t com_new(uint32_t vtable, uint32_t extra_bytes);
uint32_t com_object(const char *iface, const char *const *methods, const HostFn *impl, int n, uint32_t extra_bytes);
uint32_t g_alloc(uint32_t n, int zero);
void g_free(uint32_t p);
uint32_t g_size(uint32_t p);
uint32_t g_realloc(uint32_t p, uint32_t n, int zero);
uint32_t g_strdup(const char *s);
extern int rt_trace; // MP2_TRACE=1: log every Windows call the game makes
#endif
