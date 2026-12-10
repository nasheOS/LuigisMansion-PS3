// PS3 (Cell SDK) entry point: loads the user's game files from the install root
// (/dev_hdd0/game/LM36001/USRDIR, the counterpart of the Xbox 360's game: folder), boots the
// recompiled game. Mirror of Source/xbox360/main360.cpp.
#include "../runtime/runtime.h"
#include "../runtime/log.h"
#include "../hle/hle_thread.h"
#include "lm_ps3_platform.h"
#include <stdio.h>
#include <string.h>
#include <sys/sys_time.h>
#include <sys/process.h>
#include <sys/timer.h>
#include <cell/sysmodule.h>

#ifndef LM_VERSION
#define LM_VERSION "dev"
#endif

// Primary PPU thread: priority 1001 with a 4 MiB stack (every guest call is a host call, and the
// game nests deeply during loads: the Xbox 360 build links a 4 MiB stack for the same reason).
SYS_PROCESS_PARAM(1001, 0x400000);

u64 time_base() {
    // Guest time base: 40.5 MHz ticks (kTimerClock), as OSGetTime sees it. sys_time is microseconds.
    static u64 t0 = 0;
    const u64 now = sys_time_get_system_time();
    if (!t0) t0 = now;
    const u64 us = now - t0;
    return (us / 2) * 81 + (us & 1) * 40 + (us & 1);  // us * 40.5 without overflow for years of uptime
}

extern "C" void GXPC_SetWidescreen(float widthOver43);  // Source/gxrsx (RSX back end)

static Ctx s_mainCtx;
u32 g_fstAddr = 0;  // the FST in guest memory (hle_dvd.cpp)

static bool load_fst(const char* root, u32* fstAddr, u32* fstSize) {
    char path[256];
    _snprintf(path, sizeof path, "%s/sys/fst.bin", root);
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *fstSize = (u32)n;
    *fstAddr = (0x81800000 - (u32)n) & ~31u;
    const bool ok = fread(hostp(*fstAddr), 1, n, f) == (size_t)n;
    fclose(f);
    return ok;
}

static void root_path(char* out, size_t size, const char* root, const char* rel) {
    _snprintf(out, size, "%s/%s", root, rel);
    out[size - 1] = 0;
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;
    const char* root = lm_ps3_root();
    char path[256];

    cellSysmoduleLoadModule(CELL_SYSMODULE_FS);
    cellSysmoduleLoadModule(CELL_SYSMODULE_IO);

    root_path(path, sizeof path, root, "lm360.log");
    lm_log_open(path, LM_VERSION "-ps3 (" __DATE__ " " __TIME__ ")");
    if (!mem_init()) lm_fatal("cannot allocate %u MiB of guest memory", kHostMemSize >> 20);
    lm_log("[rt] guest memory at %p", g_mem);
    lm_log("[ps3] root %s", root);

    // Widescreen (16:9, Hor+): the PS3 output is always widescreen-capable here; lm360_43.txt next to
    // the SELF forces the original 4:3 picture (as on Xbox 360).
    {
        root_path(path, sizeof path, root, "lm360_43.txt");
        FILE* force43 = fopen(path, "rb");
        if (force43) fclose(force43);
        const bool wide = !force43;
        if (wide) GXPC_SetWidescreen((16.0f / 9.0f) / (4.0f / 3.0f));
        lm_log("[gx] display: %s", wide ? "16:9 (Hor+)" : "4:3 (lm360_43.txt)");
    }

    // Language (Source/ps3/lm_language_ps3.cpp): LM_LANGUAGE in lm_env.txt; no D3D menu on PS3.
    extern void lm_language_choose();
    extern void lm_language_patch_dol();
    lm_language_choose();

    extern bool lm_gx_init(void* mem, u32 memSize);
    if (!lm_gx_init(g_mem, kMem1Size)) lm_log("[gx] RSX renderer init failed: continuing without picture");
    else lm_log("[gx] renderer ready (sms_gx core + RSX back end)");

    extern void prof_start();
    prof_start();
    dispatch_init();
    hooks_init();

    u32 entry = 0;
    root_path(path, sizeof path, root, "sys/main.dol");
    if (!boot_load_dol(path, &entry))
        lm_fatal("%s is missing: copy the European disc's sys and files folders into the install root", path);
    lm_language_patch_dol();

    u32 fstAddr = 0, fstSize = 0;
    if (!load_fst(root, &fstAddr, &fstSize)) lm_fatal("sys/fst.bin is missing");
    boot_setup_lowmem("GLMP01", fstAddr, fstSize);
    g_fstAddr = fstAddr;
    lm_log("[boot] FST %08X size %X; entering %08X (%s)", fstAddr, fstSize, entry, sym_name(entry));
    lm_log_flush();

    memset(&s_mainCtx, 0, sizeof(s_mainCtx));
    s_mainCtx.msr = 0x8000;
    s_mainCtx.r[1] = 0x81800000 - 0x100;  // __init_registers sets the real stack
    sched_init(s_mainCtx);
    extern bool g_watchArmed;
    g_watchArmed = true;
    guest_call(s_mainCtx, entry);
    lm_log("[boot] the game's entry returned");
    lm_log_flush();
    for (;;) sys_timer_usleep(1000000);
    return 0;
}
