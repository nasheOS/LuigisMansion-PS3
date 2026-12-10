// Fiber control blocks and the C side of the switch (fiber_ps3.S). PS3 port of the Win32 fiber
// calls hle_thread.cpp uses on Xbox 360 (CreateFiber/SwitchToFiber/DeleteFiber/GetCurrentFiber).
#include "lm_ps3_platform.h"
#include <stdlib.h>
#include <string.h>
#include <sys/sys_time.h>
#include <sys/timer.h>

// Context byte layout shared with fiber_ps3.S (CTX_* offsets there).
struct LmFiber {
    void* stack;
    size_t stackSize;
    void (*entry)(void*);
    void* arg;
    uint64_t sp;     // CTX_SP
    uint64_t lr;     // CTX_LR
    uint32_t cr;     // CTX_CR
    uint32_t pad;
    uint64_t r14[18];
    double f20[12];
    uint8_t v20[12 * 16];
};

extern void lm_fiber_switch_asm(struct LmFiber* fromCtx, struct LmFiber* toCtx);
extern void lm_fiber_trampoline(void);

static LmFiber* s_current = 0;

const char* lm_ps3_root(void) {
    // The SELF lives in USRDIR; on CFW the game data folder next to it is writable. app_home points
    // at the same place when launched from /dev_hdd0/game, but the absolute path also works from
    // multiman-style launches copying the folder. Title id LM3600001 (9 chars, as PARAM.SFO expects).
    return "/dev_hdd0/game/LM3600001/USRDIR";
}

uint32_t lm_ms(void) { return (uint32_t)(sys_time_get_system_time() / 1000); }

void lm_sleep_ms(uint32_t ms) { sys_timer_usleep((uint64_t)ms * 1000); }

void lm_barrier(void) { __asm__ volatile("sync" ::: "memory"); }

LmFiber* lm_fiber_create(size_t stackSize, void (*entry)(void*), void* arg) {
    LmFiber* f = (LmFiber*)calloc(1, sizeof(*f));
    if (!f) return 0;
    void* stack = malloc(stackSize);
    if (!stack) { free(f); return 0; }
    f->stack = stack;
    f->stackSize = stackSize;
    f->entry = entry;
    f->arg = arg;
    // First switch lands in lm_fiber_trampoline with r30/r31 set as below, on this stack.
    uintptr_t top = ((uintptr_t)stack + stackSize) & ~(uintptr_t)15;
    f->sp = (uint64_t)top;
    f->lr = (uint64_t)(uintptr_t)&lm_fiber_trampoline;
    f->r14[16] = (uint64_t)(uintptr_t)arg;    // r30
    f->r14[17] = (uint64_t)(uintptr_t)entry;  // r31
    s_current = f;
    return f;
}

void lm_fiber_delete(LmFiber* f) {
    if (!f) return;
    free(f->stack);
    free(f);
}

LmFiber* lm_fiber_current_register(void) {
    LmFiber* f = (LmFiber*)calloc(1, sizeof(*f));
    if (f) s_current = f;
    return f;
}

LmFiber* lm_fiber_current(void) { return s_current; }

void lm_fiber_switch(LmFiber* from, LmFiber* to) {
    if (!from || !to || from == to) {
        // Switching to ourselves (boot fiber registration): still save/restore so the context is
        // captured; from == to goes through the asm and returns to the saved lr.
        if (!from || !to) return;
    }
    s_current = to;
    lm_fiber_switch_asm(from, to);
    // Resumed here when another fiber switches back to `from`.
    s_current = from;
}
