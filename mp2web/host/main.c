// Native launcher: loads the game image, starts the DLLs the EXE imports (in dependency order), then the EXE.
#include "win32.h"
#include <stdio.h>
#include <stdlib.h>

#ifdef __EMSCRIPTEN__
#define main game_main // in the browser host/web.c owns main and runs this on the game's own thread
#endif
#define STACK_TOP 0x2FF00000u
#define STACK_SIZE 0x00200000u
#define TEB 0x7FFD0000u
#define PEB 0x7FFDF000u

static Cpu cpu;

int main(int argc, char **argv) {
  rt_trace = getenv("MP2_TRACE") != 0;
  rt_init(argc > 1 ? argv[1] : "out/full/image.bin");
  win32_init();
  cpu.esp = STACK_TOP;
  cpu.fcw = 0x27F;
  cpu.fs_base = TEB;
  w32(TEB, 0xFFFFFFFF);           // end of the exception handler chain
  w32(TEB + 4, STACK_TOP);
  w32(TEB + 8, STACK_TOP - STACK_SIZE);
  w32(TEB + 0x18, TEB);
  w32(TEB + 0x24, 1);             // thread id
  w32(TEB + 0x30, PEB);
  threads_init(&cpu);
  const ModEnt *exe = &mod_table[mod_count - 1];
  if (!win32_start_module(&cpu, exe)) return 1; // the DLLs the EXE imports, in dependency order
  fprintf(stderr, "start %s\n", exe->name);
  rt_guest_call(&cpu, exe->entry, 0, 0);
  return 0;
}
