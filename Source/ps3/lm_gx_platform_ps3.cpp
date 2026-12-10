// Platform hooks the sms_gx core expects from its host (the PS3 counterpart of
// Source/gx/lm_gx_platform.cpp): getenv from lm_env.txt next to the SELF (the PS3 has no
// environment), the GX log file, and the no-op waits of the render thread (the RSX back end runs
// on the game thread, so there is nothing to service).
#include "lm_ps3_platform.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <math.h>

extern "C" {

// No environment on the console: KEY=VALUE lines of lm_env.txt stand in for it (diagnostics such as
// SMS_XE_DEBUG of the GX core; the RSX back end reads none of the Xbox ones). Without the file every
// switch stays at its default.
static char s_env[4096];
static int s_envLoaded = 0;
char* getenv(const char* name) {
    if (!s_envLoaded) {
        s_envLoaded = 1;
        char path[256];
        snprintf(path, sizeof path, "%s/lm_env.txt", lm_ps3_root());
        FILE* f = fopen(path, "rb");
        if (f) {
            size_t n = fread(s_env, 1, sizeof(s_env) - 2, f);
            s_env[n] = 0;
            fclose(f);
        }
    }
    const size_t len = strlen(name);
    for (char* p = s_env; *p;) {
        char* e = p;
        while (*e && *e != '\n' && *e != '\r') e++;
        if ((size_t)(e - p) > len && !strncmp(p, name, len) && p[len] == '=') {
            static char val[256];
            size_t n = (size_t)(e - p) - len - 1;
            if (n > 255) n = 255;
            memcpy(val, p + len + 1, n);
            val[n] = 0;
            return val;
        }
        p = *e ? e + 1 : e;
    }
    return 0;
}

FILE* xe_logfile(void) {
    static FILE* f = 0;
    if (!f) {
        char path[256];
        snprintf(path, sizeof path, "%s/lm360_gx.log", lm_ps3_root());
        f = fopen(path, "w");
    }
    return f;
}

// The game-side waits of the core poll the Sunshine port's own OS and DSP; LM's OS is HLE in
// Source/hle and the render thread (which doesn't exist here) must never run it, so these do nothing.
int port_audio_dsp_reply_ready(void) { return 0; }
void port_irq_check(void) {}
double port_idle_seconds(void) { return 0.0; }
void xe_bench_frame(double, double, double, double, double, double, unsigned, unsigned) {}
volatile long g_xeCondSignals = 0, g_xeCondWaits = 0;
float sms_msl_sinf(float x) { return sinf(x); }
float sms_msl_cosf(float x) { return cosf(x); }

}  // extern "C"

double g_dspSeconds = 0.0;
