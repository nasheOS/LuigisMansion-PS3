// PS3 platform services for LuigisMansion-X360 (Cell SDK 475): the install root, millisecond/sleep
// helpers and the fiber context switch the guest-thread scheduler (Source/hle/hle_thread.cpp) needs
// in place of Win32 fibers (CreateFiber/SwitchToFiber), which the PS3 does not have.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Install root (no trailing slash): the SELF's USRDIR under /dev_hdd0/game/<TITLEID>/USRDIR, the PS3
// counterpart of the Xbox 360's "game:" folder next to default.xex. Layout inside:
//   sys/main.dol, sys/fst.bin, files/...   (the European disc, Tools/rvz_extract.py)
//   lm360.log, lm360_gx.log, lm_env.txt, saves/card_a/, lang/<code>/
const char* lm_ps3_root(void);

// Milliseconds since boot (sys_time_get_system_time based) and a millisecond sleep. The guest time
// base (main_ps3.cpp) is a different scale (40.5 MHz ticks); these are only for host-side timeouts.
uint32_t lm_ms(void);
void lm_sleep_ms(uint32_t ms);

// Full store barrier (the PowerPC "sync") + compiler barrier: MemoryBarrier() on Xbox.
void lm_barrier(void);

// --- fibers: cooperative stackful context switch, Win32-fiber semantics ---------------------------
// A fiber control block (created by lm_fiber_create or lm_fiber_init_current for the running thread).
// Switches happen only on the main PPU thread, which is where the guest scheduler runs.
typedef struct LmFiber LmFiber;

LmFiber* lm_fiber_create(size_t stackSize, void (*entry)(void*), void* arg);  // mallocs control + stack
void lm_fiber_delete(LmFiber* f);
// Register the running execution as a fiber (the main thread, before sched_init): captures the
// context in place. Returns the control block (never freed, lives as long as the process).
LmFiber* lm_fiber_current_register(void);
void lm_fiber_switch(LmFiber* from, LmFiber* to);
LmFiber* lm_fiber_current(void);           // last fiber switched to/from on this thread (0 before init)

#ifdef __cplusplus
}
#endif
