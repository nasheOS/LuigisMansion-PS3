// LM360 PS3: languages. The Xbox 360 build shows a D3D message box before the game starts
// (Source/xbox360/lm_language.cpp); the PS3 has no equivalent cheap box, so the pack is chosen by
// LM_LANGUAGE in lm_env.txt (en = the disc's own text, pt = the Brazilian pack under lang/pt).
// The pack takes the game's English slot, as on Xbox.
#include "../runtime/runtime.h"
#include "../runtime/log.h"
#include "lm_ps3_platform.h"
#include <stdio.h>
#include <string.h>

extern "C" char* getenv(const char* name);  // lm_env.txt (Source/ps3/lm_gx_platform_ps3.cpp)

static int lm_stricmp(const char* a, const char* b) {  // PS3 has no _stricmp/strcasecmp
    while (*a && *b) {
        const int ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : (unsigned char)*a;
        const int cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : (unsigned char)*b;
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}
#define _stricmp lm_stricmp

const char* g_lmLang = 0;  // the pack in use ("pt"), or 0: the disc's own text

namespace {

bool has_pack(const char* code) {
    char path[256];
    _snprintf(path, sizeof path, "%s/lang/%s/pack.txt", lm_ps3_root(), code);
    path[sizeof path - 1] = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

}  // namespace

// The language for this run: a pack's code, or 0 for the disc's own text.
void lm_language_choose() {
    const char* env = getenv("LM_LANGUAGE");
    const char* chosen = 0;
    if (env && env[0] && _stricmp(env, "ask") != 0) {
        chosen = env;
        lm_log("[lang] LM_LANGUAGE=%s (lm_env.txt)", env);
    }
    if (chosen && _stricmp(chosen, "en") != 0 && has_pack(chosen)) {
        static char code[16];
        _snprintf(code, sizeof code, "%s", chosen);
        code[sizeof code - 1] = 0;
        g_lmLang = code;
    } else if (chosen && _stricmp(chosen, "en") != 0) {
        lm_log("[lang] no pack at lang/%s (pack.txt): the disc's text", chosen);
    }
    lm_log("[lang] %s", g_lmLang ? g_lmLang : "disc text (en)");
}

// The pack's texts of main.dol (dol.txt: <address> <original hex> <new hex>), each only where the original is.
void lm_language_patch_dol() {
    if (!g_lmLang) return;
    char path[256];
    _snprintf(path, sizeof path, "%s/lang/%s/dol.txt", lm_ps3_root(), g_lmLang);
    path[sizeof path - 1] = 0;
    FILE* f = fopen(path, "rb");
    if (!f) {
        lm_log("[lang] %s missing: main.dol texts unchanged", path);
        return;
    }
    static char line[2048];
    u8 oldb[512], newb[512];
    int done = 0, skipped = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] < ' ') continue;
        unsigned addr = 0;
        char oh[1100], nh[1100];
        if (sscanf(line, "%x %1099s %1099s", &addr, oh, nh) != 3) continue;
        const int n = (int)strlen(oh) / 2;
        if (n <= 0 || n > 512 || (int)strlen(nh) != n * 2) { skipped++; continue; }
        for (int i = 0; i < n; i++) {
            unsigned a, b;
            sscanf(oh + i * 2, "%2x", &a);
            sscanf(nh + i * 2, "%2x", &b);
            oldb[i] = (u8)a;
            newb[i] = (u8)b;
        }
        bool same = addr >= 0x80000000u && addr + n <= 0x81800000u;
        for (int i = 0; same && i < n; i++) same = rd8(addr + i) == oldb[i];
        if (!same) { skipped++; continue; }
        for (int i = 0; i < n; i++) wr8(addr + i, newb[i]);
        done++;
    }
    fclose(f);
    lm_log("[lang] main.dol: %d texts replaced, %d not found", done, skipped);
}
