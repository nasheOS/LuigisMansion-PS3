// RSX back end of sms_gx (see rsx_gx.h): device/surfaces, the vertex batch with its XF transform
// on the PPU, pipeline state, EFB copies/present/peeks, and the GXPC entry points the glue
// (Source/gx/lm_gx_glue.cpp) drives. Single-threaded on the game thread (the Xbox back end's
// SMS_XE_GX_THREAD=0 mode): every call lands in the GCM FIFO in order.
#include "rsx_gx.h"
#include "../runtime/log.h"
#include "../runtime/runtime.h"
#include "gx_internal.h"
#include "sms_gx/gx_pc.h"
#include <cell/gcm.h>
#include <sysutil/sysutil_sysparam.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sys_time.h>
#include <sys/timer.h>

using namespace cell::Gcm;

namespace gx {

uint32_t g_displayFrames = 0;
bool g_gxStats = false;
double g_flushSeconds = 0.0;
uint32_t g_traceLastVat = 0;

namespace rsx {

// ------------------------------------------------------------------ device state
uint32_t s_localBase = 0;
uint32_t s_localOffset = 0;
uint32_t s_localTexBase = 0;
static uint32_t s_localSize = 0;
uint32_t g_efbColorOffset = 0, g_efbDepthOffset = 0, g_efbColorPitch = 0, g_efbDepthPitch = 0;
uint32_t g_dispW = 1280, g_dispH = 720;
uint32_t g_dispColorOffset[2] = {0, 0}, g_dispPitch = 0;
int g_dispIndex = 0;
static bool s_ready = false;
static bool s_flippedOnce = false;
static uint32_t s_efbGen = 1;
static bool s_wide = false;

void texFailLog(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    logmsg("%s", buf);
}

uint32_t allocLocal(uint32_t size, uint32_t align, void** cpuPtr) {
    uint32_t aligned = (s_localOffset + align - 1) & ~(align - 1);
    const uint32_t rounded = (size + 1023) & ~1023u;
    if (aligned + rounded > s_localSize) {
        // Out of local memory: fail this upload (the caller binds the white texture) rather than
        // dropping the cache mid-frame, which would corrupt draws already queued this flush.
        logmsg("[rsx] local memory exhausted (%u of %u)", s_localOffset, s_localSize);
        if (cpuPtr) *cpuPtr = 0;
        return 0;
    }
    s_localOffset = aligned + rounded;
    if (cpuPtr) *cpuPtr = (void*)(uintptr_t)(s_localBase + aligned);
    return aligned;
}

void localResetTextures() { s_localOffset = s_localTexBase; }

static uint32_t allocFixed(uint32_t size, uint32_t align, void** cpuPtr) {
    const uint32_t aligned = (s_localOffset + align - 1) & ~(align - 1);
    s_localOffset = aligned + ((size + 1023) & ~1023u);
    if (cpuPtr) *cpuPtr = (void*)(uintptr_t)(s_localBase + aligned);
    return aligned;
}

void gpuFinish() {
    if (s_ready) cellGcmFinish(1);
}

void setEfbSurface() {
    CellGcmSurface sf;
    memset(&sf, 0, sizeof(sf));
    sf.colorFormat = CELL_GCM_SURFACE_A8R8G8B8;
    sf.colorTarget = CELL_GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = CELL_GCM_LOCATION_LOCAL;
    sf.colorOffset[0] = g_efbColorOffset;
    sf.colorPitch[0] = g_efbColorPitch;
    for (int i = 1; i < 4; i++) {
        sf.colorLocation[i] = CELL_GCM_LOCATION_LOCAL;
        sf.colorOffset[i] = 0;
        sf.colorPitch[i] = 64;
    }
    sf.depthFormat = CELL_GCM_SURFACE_Z24S8;
    sf.depthLocation = CELL_GCM_LOCATION_LOCAL;
    sf.depthOffset = g_efbDepthOffset;
    sf.depthPitch = g_efbDepthPitch;
    sf.type = CELL_GCM_SURFACE_PITCH;
    sf.antialias = CELL_GCM_SURFACE_CENTER_1;
    sf.width = EFB_W;
    sf.height = EFB_H;
    sf.x = 0;
    sf.y = 0;
    cellGcmSetSurface(&sf);
}

void setBlitSurface(uint32_t colorOffset, uint32_t pitch, uint32_t w, uint32_t h, bool withDepth) {
    CellGcmSurface sf;
    memset(&sf, 0, sizeof(sf));
    sf.colorFormat = CELL_GCM_SURFACE_A8R8G8B8;
    sf.colorTarget = CELL_GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = CELL_GCM_LOCATION_LOCAL;
    sf.colorOffset[0] = colorOffset;
    sf.colorPitch[0] = pitch;
    for (int i = 1; i < 4; i++) {
        sf.colorLocation[i] = CELL_GCM_LOCATION_LOCAL;
        sf.colorOffset[i] = 0;
        sf.colorPitch[i] = 64;
    }
    if (withDepth) {
        sf.depthFormat = CELL_GCM_SURFACE_Z24S8;
        sf.depthLocation = CELL_GCM_LOCATION_LOCAL;
        sf.depthOffset = g_efbDepthOffset;
        sf.depthPitch = g_efbDepthPitch;
    } else {
        sf.depthFormat = CELL_GCM_SURFACE_Z24S8;
        sf.depthLocation = CELL_GCM_LOCATION_LOCAL;
        sf.depthOffset = g_efbDepthOffset;
        sf.depthPitch = g_efbDepthPitch;
    }
    sf.type = CELL_GCM_SURFACE_PITCH;
    sf.antialias = CELL_GCM_SURFACE_CENTER_1;
    sf.width = uint16_t(w);
    sf.height = uint16_t(h);
    sf.x = 0;
    sf.y = 0;
    cellGcmSetSurface(&sf);
}

// ------------------------------------------------------------------ embedded shaders
extern "C" {
extern uint32_t _binary_lm_vs_vpo_start, _binary_lm_vs_vpo_end;
extern uint32_t _binary_blit_vs_vpo_start, _binary_blit_vs_vpo_end;
extern uint32_t _binary_blit_fp_fpo_start, _binary_blit_fp_fpo_end;
extern uint32_t _binary_clear_fp_fpo_start, _binary_clear_fp_fpo_end;
extern uint32_t _binary_depthpack_fp_fpo_start, _binary_depthpack_fp_fpo_end;
extern uint32_t _binary_lm_fp1_0_fpo_start, _binary_lm_fp1_0_fpo_end;
extern uint32_t _binary_lm_fp2_0_fpo_start, _binary_lm_fp2_0_fpo_end;
extern uint32_t _binary_lm_fp3_0_fpo_start, _binary_lm_fp3_0_fpo_end;
extern uint32_t _binary_lm_fp4_0_fpo_start, _binary_lm_fp4_0_fpo_end;
extern uint32_t _binary_lm_fp6_0_fpo_start, _binary_lm_fp6_0_fpo_end;
extern uint32_t _binary_lm_fp8_0_fpo_start, _binary_lm_fp8_0_fpo_end;
extern uint32_t _binary_lm_fp1_1_fpo_start, _binary_lm_fp1_1_fpo_end;
extern uint32_t _binary_lm_fp2_1_fpo_start, _binary_lm_fp2_1_fpo_end;
extern uint32_t _binary_lm_fp3_1_fpo_start, _binary_lm_fp3_1_fpo_end;
extern uint32_t _binary_lm_fp4_1_fpo_start, _binary_lm_fp4_1_fpo_end;
}

struct ShaderBin {
    const uint32_t* start;
    const uint32_t* end;
};

static ShaderBin binOf(const uint32_t* s, const uint32_t* e) {
    ShaderBin b;
    b.start = s;
    b.end = e;
    return b;
}

CGprogram g_vsProg = 0;
void* g_vsUcode = 0;
CGprogram g_blitVs = 0, g_blitFp = 0, g_clearFp = 0, g_depthFp = 0;
void* g_blitVsUcode = 0;
uint32_t g_blitFpOffset = 0, g_clearFpOffset = 0, g_depthFpOffset = 0;
FpProg g_fpProgs[16];
static int g_fpProgCount = 0;

static CGparameter namedParam(CGprogram prog, const char* name) {
    return prog ? cellGcmCgGetNamedParameter(prog, name) : (CGparameter)0;
}

static int paramUnit(CGprogram prog, const char* name, int fallback) {
    CGparameter p = namedParam(prog, name);
    if (!p) return fallback;
    const int r = int(cellGcmCgGetParameterResource(prog, p)) - int(CG_ATTR0);
    return r >= 0 ? r : fallback;
}

// Copy a fragment program's ucode into local memory (its consts live in that copy) and query
// the named parameters the upload uses.
static bool loadFpProg(FpProg& out, const ShaderBin& bin, int stages, bool withInd) {
    memset(&out, 0, sizeof(out));
    out.numStages = stages;
    out.withInd = withInd;
    out.prog = (CGprogram)(const void*)bin.start;
    if (!out.prog) return false;
    cellGcmCgInitProgram(out.prog);
    void* ucode = 0;
    uint32_t usize = 0;
    cellGcmCgGetUCode(out.prog, &ucode, &usize);
    if (!ucode || !usize) return false;
    void* cpuPtr = 0;
    out.ucodeOffset = allocFixed(usize + 4096, 64, &cpuPtr);
    out.ucodeLocal = cpuPtr;
    out.ucodeSize = usize;
    if (cpuPtr) memcpy(cpuPtr, ucode, usize);
    out.pTevreg = namedParam(out.prog, "u_tevreg");
    out.pFog = namedParam(out.prog, "u_fog");
    out.pFogColor = namedParam(out.prog, "u_fogcolor");
    out.pFogSel = namedParam(out.prog, "u_fogsel");
    out.pAlphaRef = namedParam(out.prog, "u_alpharef");
    out.pAcmp = namedParam(out.prog, "u_acmp");
    out.pAop = namedParam(out.prog, "u_aop");
    out.pKonst = namedParam(out.prog, "u_konst");
    out.pCm = namedParam(out.prog, "u_cm");
    out.pAm = namedParam(out.prog, "u_am");
    out.pTc = namedParam(out.prog, "u_tc");
    out.pChan = namedParam(out.prog, "u_chan");
    out.pSw = namedParam(out.prog, "u_sw");
    out.pS0 = namedParam(out.prog, "u_s0");
    out.pS1 = namedParam(out.prog, "u_s1");
    out.pCmp = namedParam(out.prog, "u_cmp");
    out.pDest = namedParam(out.prog, "u_dest");
    out.pUvs = namedParam(out.prog, "u_uvs");
    out.pWrp = namedParam(out.prog, "u_wrp");
    if (withInd) {
        out.pIn0 = namedParam(out.prog, "u_in0");
        out.pIn1 = namedParam(out.prog, "u_in1");
        out.pIn2 = namedParam(out.prog, "u_in2");
        out.pIndTc = namedParam(out.prog, "u_indtc");
        out.pTsz = namedParam(out.prog, "u_tsz");
        out.pIndb = namedParam(out.prog, "u_indb");
        out.pIndMtx = namedParam(out.prog, "u_indmtx");
    }
    char name[24];
    for (int i = 0; i < 16; i++) {
        _snprintf(name, sizeof name, "u_tex%d", i);
        out.texUnit[i] = paramUnit(out.prog, name, i);
    }
    for (int i = 0; i < 4; i++) {
        _snprintf(name, sizeof name, "u_itex%d", i);
        out.indUnit[i] = paramUnit(out.prog, name, 8 + i);
    }
    const int n = fpConstCount(stages, withInd);
    out.constCount = n;
    out.constBase = (float*)malloc(size_t(n) * 16);
    out.shadow.assign(size_t(n) * 4, 0.0f);
    // Element handles by packed vec4 index.
    struct ElemName {
        const char* base;
        int index0;  // packed vec4 where this array starts
    };
    ElemName elems[] = {
        {"u_tevreg", 0}, {"u_fog", 4}, {"u_fogcolor", 5}, {"u_fogsel", 6}, {"u_alpharef", 8},
        {"u_acmp", 9}, {"u_aop", 13}, {"u_konst", 14},
    };
    const int konstAt = 14;
    const int cmAt = konstAt + stages;
    const int amAt = cmAt + stages * 16;
    const int tcAt = amAt + stages * 8;
    const int chanAt = tcAt + stages * 2;
    const int swAt = chanAt + stages * 2;
    const int s0At = swAt + stages;
    const int s1At = s0At + stages;
    const int cmpAt = s1At + stages;
    const int destAt = cmpAt + stages;
    const int uvsAt = destAt + stages * 2;
    const int wrpAt = uvsAt + stages;
    const int indAt = wrpAt + stages;
    struct ArrDef {
        const char* base;
        int at, count;
    };
    ArrDef arrs[] = {
        {"u_cm", cmAt, stages * 16}, {"u_am", amAt, stages * 8}, {"u_tc", tcAt, stages * 2},
        {"u_chan", chanAt, stages * 2}, {"u_sw", swAt, stages}, {"u_s0", s0At, stages},
        {"u_s1", s1At, stages}, {"u_cmp", cmpAt, stages}, {"u_dest", destAt, stages * 2},
        {"u_uvs", uvsAt, stages}, {"u_wrp", wrpAt, stages},
    };
    for (size_t i = 0; i < sizeof(elems) / sizeof(elems[0]); i++)
        out.elem[elems[i].index0] = namedParam(out.prog, elems[i].base);
    for (size_t i = 0; i < sizeof(arrs) / sizeof(arrs[0]); i++) {
        // "u_fog"/"u_fogcolor" style single params above already cover the [0] slots; arrays by element name.
        for (int k = 0; k < arrs[i].count; k++) {
            _snprintf(name, sizeof name, "%s[%d]", arrs[i].base, k);
            out.elem[arrs[i].at + k] = namedParam(out.prog, name);
        }
    }
    out.elem[0] = out.pTevreg;
    out.elem[4] = out.pFog;
    out.elem[5] = out.pFogColor;
    out.elem[6] = namedParam(out.prog, "u_fogsel[0]");
    out.elem[7] = namedParam(out.prog, "u_fogsel[1]");
    out.elem[8] = out.pAlphaRef;
    out.elem[13] = out.pAop;
    for (int i = 0; i < 4; i++) {
        _snprintf(name, sizeof name, "u_acmp[%d]", i);
        out.elem[9 + i] = namedParam(out.prog, name);
    }
    for (int i = 0; i < 4; i++) {
        _snprintf(name, sizeof name, "u_tevreg[%d]", i);
        out.elem[i] = namedParam(out.prog, name);
    }
    if (withInd) {
        const char* ibases[6] = {"u_in0", "u_in1", "u_in2", "u_indtc", "u_tsz", "u_indb"};
        for (int b = 0; b < 6; b++)
            for (int k = 0; k < stages; k++) {
                _snprintf(name, sizeof name, "%s[%d]", ibases[b], k);
                out.elem[indAt + b * stages + k] = namedParam(out.prog, name);
            }
        for (int k = 0; k < 6; k++) {
            _snprintf(name, sizeof name, "u_indmtx[%d]", k);
            out.elem[indAt + stages * 6 + k] = namedParam(out.prog, name);
        }
    }
    return true;
}

FpProg* g_fpProgFor(int numStages, bool withInd) {
    for (int i = 0; i < g_fpProgCount; i++)
        if (g_fpProgs[i].numStages == numStages && g_fpProgs[i].withInd == withInd) return &g_fpProgs[i];
    return 0;
}

void setFpConst(FpProg& p, CGparameter param, const float* v4) {
    if (param) cellGcmSetFragmentProgramParameter(p.prog, param, v4, p.ucodeOffset);
}

// Upload the packed const block, only the vec4s that changed since this program's last draw.
void uploadFpConsts(FpProg& p) {
    const int n = p.constCount;
    for (int i = 0; i < n; i++) {
        const float* v = p.constBase + size_t(i) * 4;
        float* sh = &p.shadow[size_t(i) * 4];
        if (v[0] != sh[0] || v[1] != sh[1] || v[2] != sh[2] || v[3] != sh[3]) {
            setFpConst(p, p.elem[i], v);
            sh[0] = v[0];
            sh[1] = v[1];
            sh[2] = v[2];
            sh[3] = v[3];
        }
    }
    cellGcmSetUpdateFragmentProgramParameter(p.ucodeOffset);
}

// ------------------------------------------------------------------ blits (present / copies / clears / peeks)
static float* g_blitVerts = 0;  // pos(4) + uv(4) per vertex, two triangles (main memory, rewritten per blit)
static uint32_t g_blitVertsOffset = 0;
static int g_blitTexUnit = -1, g_clearUnit = -1, g_depthUnit = -1;

static void setBlitVerts(float cx0, float cy0, float cx1, float cy1, float u0, float v0, float u1, float v1, float z) {
    // Two triangles over the clip rectangle (x right, y up in clip space).
    const float vv[6][8] = {
        {cx0, cy1, z, 1.0f, u0, v0, 0, 0}, {cx1, cy1, z, 1.0f, u1, v0, 0, 0}, {cx0, cy0, z, 1.0f, u0, v1, 0, 0},
        {cx1, cy1, z, 1.0f, u1, v0, 0, 0}, {cx1, cy0, z, 1.0f, u1, v1, 0, 0}, {cx0, cy0, z, 1.0f, u0, v1, 0, 0},
    };
    memcpy(g_blitVerts, vv, sizeof(vv));
}

// Bind the EFB (colour or depth) as a texture on `unit` (pitch surface, linear).
static void bindEfbTexture(int unit, bool depth, bool linear) {
    CellGcmTexture t;
    memset(&t, 0, sizeof(t));
    if (depth) {
        t.format = CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT | CELL_GCM_TEXTURE_NR;
        t.pitch = g_efbDepthPitch;
    } else {
        t.format = CELL_GCM_TEXTURE_A8R8G8B8 | CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_NR;
        t.pitch = g_efbColorPitch;
    }
    t.mipmap = 1;
    t.dimension = CELL_GCM_TEXTURE_DIMENSION_2;
    t.cubemap = CELL_GCM_FALSE;
    t.remap = CELL_GCM_REMAP_MODE(CELL_GCM_TEXTURE_REMAP_ORDER_XYXY,
                                  CELL_GCM_TEXTURE_REMAP_FROM_A, CELL_GCM_TEXTURE_REMAP_FROM_R,
                                  CELL_GCM_TEXTURE_REMAP_FROM_G, CELL_GCM_TEXTURE_REMAP_FROM_B,
                                  CELL_GCM_TEXTURE_REMAP_REMAP, CELL_GCM_TEXTURE_REMAP_REMAP,
                                  CELL_GCM_TEXTURE_REMAP_REMAP, CELL_GCM_TEXTURE_REMAP_REMAP);
    t.width = EFB_W;
    t.height = EFB_H;
    t.depth = 1;
    t.location = CELL_GCM_LOCATION_LOCAL;
    t.offset = depth ? g_efbDepthOffset : g_efbColorOffset;
    cellGcmSetTexture(uint32_t(unit), &t);
    cellGcmSetTextureControl(uint32_t(unit), CELL_GCM_TRUE, 0, 0, CELL_GCM_TEXTURE_MAX_ANISO_1);
    cellGcmSetTextureAddress(uint32_t(unit), CELL_GCM_TEXTURE_CLAMP_TO_EDGE, CELL_GCM_TEXTURE_CLAMP_TO_EDGE,
                             CELL_GCM_TEXTURE_CLAMP_TO_EDGE, CELL_GCM_TEXTURE_UNSIGNED_REMAP_NORMAL,
                             CELL_GCM_TEXTURE_ZFUNC_LESS, 0);
    cellGcmSetTextureFilter(uint32_t(unit), 0,
                            linear ? CELL_GCM_TEXTURE_LINEAR : CELL_GCM_TEXTURE_NEAREST,
                            linear ? CELL_GCM_TEXTURE_LINEAR : CELL_GCM_TEXTURE_NEAREST,
                            CELL_GCM_TEXTURE_CONVOLUTION_QUINCUNX);
}

void setViewportFull(uint32_t w, uint32_t h) {
    float scale[4] = {float(w) * 0.5f, float(h) * -0.5f, 0.5f, 0.0f};
    float offset[4] = {float(w) * 0.5f, float(h) * 0.5f, 0.5f, 0.0f};
    cellGcmSetViewport(0, 0, uint16_t(w), uint16_t(h), 0.0f, 1.0f, scale, offset);
}

static void drawBlitQuad() {
    cellGcmSetVertexDataArray(0, 0, 32, 4, CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_MAIN, g_blitVertsOffset);
    cellGcmSetVertexDataArray(1, 0, 32, 4, CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_MAIN, g_blitVertsOffset + 16);
    for (int i = 2; i < 16; i++)
        cellGcmSetVertexDataArray(uint32_t(i), 0, 1, 0, CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_LOCAL, 0);
    cellGcmSetDrawArrays(CELL_GCM_PRIMITIVE_TRIANGLES, 0, 6);
}

// Blit an EFB rectangle into the current target (surface+viewport already set to the full target).
// The quad covers clip rect (cx0,cy0)-(cx1,cy1) (y up) with the rectangle's uv.
static void blitEfbRectImpl(int x, int y, int w, int h, bool depthSrc, bool nearest,
                            float cx0, float cy0, float cx1, float cy1) {
    const float u0 = float(x) / float(EFB_W), u1 = float(x + w) / float(EFB_W);
    const float v0 = float(y) / float(EFB_H), v1 = float(y + h) / float(EFB_H);
    setBlitVerts(cx0, cy0, cx1, cy1, u0, v0, u1, v1, 0.0f);
    cellGcmSetVertexProgram(g_blitVs, g_blitVsUcode);
    cellGcmSetBlendEnable(CELL_GCM_FALSE);
    cellGcmSetDepthTestEnable(CELL_GCM_FALSE);
    cellGcmSetDepthMask(CELL_GCM_FALSE);
    cellGcmSetColorMask(CELL_GCM_COLOR_MASK_R | CELL_GCM_COLOR_MASK_G | CELL_GCM_COLOR_MASK_B | CELL_GCM_COLOR_MASK_A);
    if (depthSrc) {
        cellGcmSetFragmentProgram(g_depthFp, g_depthFpOffset);
        bindEfbTexture(g_depthUnit, true, false);
    } else {
        cellGcmSetFragmentProgram(g_blitFp, g_blitFpOffset);
        bindEfbTexture(g_blitTexUnit, false, !nearest);
    }
    cellGcmSetUpdateFragmentProgramParameter(depthSrc ? g_depthFpOffset : g_blitFpOffset);
    drawBlitQuad();
}

void blitEfbRect(int x, int y, int w, int h, bool depthSrc, bool nearest) {
    blitEfbRectImpl(x, y, w, h, depthSrc, nearest, -1.0f, -1.0f, 1.0f, 1.0f);
}

static void waitFlip() {
    while (cellGcmGetFlipStatus() != 0) sys_timer_usleep(300);
    cellGcmResetFlipStatus();
}

void presentEfb(int x, int y, int w, int h) {
    const uint32_t W = g_dispW, H = g_dispH;
    setBlitSurface(g_dispColorOffset[g_dispIndex], g_dispPitch, W, H, false);
    setViewportFull(W, H);
    // Letterbox the copy rectangle in the display (fit, centred).
    const float rectAspect = float(w) / float(h);
    const float dispAspect = float(W) / float(H);
    float dw = float(W), dh = float(H);
    if (rectAspect > dispAspect)
        dh = float(W) / rectAspect;
    else
        dw = float(H) * rectAspect;
    const float dx = (float(W) - dw) * 0.5f, dy = (float(H) - dh) * 0.5f;
    const float cx0 = dx / float(W) * 2.0f - 1.0f, cx1 = (dx + dw) / float(W) * 2.0f - 1.0f;
    const float cy1 = 1.0f - dy / float(H) * 2.0f, cy0 = 1.0f - (dy + dh) / float(H) * 2.0f;
    blitEfbRectImpl(x, y, w, h, false, false, cx0, cy0, cx1, cy1);
    if (s_flippedOnce)
        waitFlip();
    else
        cellGcmResetFlipStatus();
    cellGcmSetFlip(uint32_t(g_dispIndex));
    cellGcmFlush();
    cellGcmSetWaitFlip();
    s_flippedOnce = true;
    g_dispIndex ^= 1;
    setEfbSurface();
}

// A copy's clear (BP_CLEAR_AR/GB/Z): a quad over the rectangle with the PE write enables.
void clearRect(int x, int y, int w, int h) {
    const uint32_t ar = g.bp[BP_CLEAR_AR], gb = g.bp[BP_CLEAR_GB], z = g.bp[BP_CLEAR_Z];
    const bool hasAlpha = (g.bp[BP_PE_CONTROL] & 7) == 1;
    const bool colour = (g.bp[BP_CMODE0] >> 3) & 1;
    const bool alpha = hasAlpha && ((g.bp[BP_CMODE0] >> 4) & 1);
    const bool depth = (g.bp[BP_ZMODE] >> 4) & 1;
    setEfbSurface();
    setViewportFull(EFB_W, EFB_H);
    cellGcmSetScissor(uint16_t(x), uint16_t(y), uint16_t(w), uint16_t(h));
    const float z01 = float(z & 0xFFFFFF) / 16777215.0f;
    const float cx0 = float(x) / float(EFB_W) * 2.0f - 1.0f, cx1 = float(x + w) / float(EFB_W) * 2.0f - 1.0f;
    const float cy1 = 1.0f - float(y) / float(EFB_H) * 2.0f, cy0 = 1.0f - float(y + h) / float(EFB_H) * 2.0f;
    setBlitVerts(cx0, cy0, cx1, cy1, 0, 0, 0, 0, z01 * 2.0f - 1.0f);
    cellGcmSetVertexProgram(g_blitVs, g_blitVsUcode);
    cellGcmSetFragmentProgram(g_clearFp, g_clearFpOffset);
    static CGparameter pColor = 0;
    static bool pColorInit = false;
    if (!pColorInit) {
        pColorInit = true;
        pColor = namedParam(g_clearFp, "u_color");
    }
    const float col[4] = {float(ar & 255) / 255.0f, float((gb >> 8) & 255) / 255.0f,
                          float(gb & 255) / 255.0f, hasAlpha ? float((ar >> 8) & 255) / 255.0f : 1.0f};
    if (pColor) cellGcmSetFragmentProgramParameter(g_clearFp, pColor, col, g_clearFpOffset);
    cellGcmSetUpdateFragmentProgramParameter(g_clearFpOffset);
    cellGcmSetBlendEnable(CELL_GCM_FALSE);
    cellGcmSetDepthTestEnable(CELL_GCM_TRUE);
    cellGcmSetDepthFunc(CELL_GCM_ALWAYS);
    cellGcmSetDepthMask(depth ? CELL_GCM_TRUE : CELL_GCM_FALSE);
    uint32_t mask = 0;
    if (colour) mask |= CELL_GCM_COLOR_MASK_R | CELL_GCM_COLOR_MASK_G | CELL_GCM_COLOR_MASK_B;
    if (alpha) mask |= CELL_GCM_COLOR_MASK_A;
    cellGcmSetColorMask(mask);
    cellGcmSetColorMaskMrt(0);
    drawBlitQuad();
    cellGcmSetScissor(0, 0, EFB_W, EFB_H);
    s_efbGen++;
}

// ------------------------------------------------------------------ peeks (readback snapshots)
static uint8_t* s_peekBuf[2] = {0, 0};  // colour, depth-packed: 640x528 RGBA in main memory
static uint32_t* s_peekSurfOff = 0;
static uint32_t s_peekGen[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};  // EFB generation each snapshot was taken at

static void peekSnapshot(bool depth) {
    if (s_peekBuf[depth] && s_peekGen[depth] == s_efbGen) return;
    flushBatch();
    const uint32_t pitch = EFB_W * 4;
    setBlitSurface(s_peekSurfOff[depth], pitch, EFB_W, EFB_H, false);
    setViewportFull(EFB_W, EFB_H);
    blitEfbRect(0, 0, EFB_W, EFB_H, depth, true);
    gpuFinish();
    setEfbSurface();
    s_peekGen[depth] = s_efbGen;
}

uint32_t peekColorImpl(int x, int y) {
    if (!s_ready || x < 0 || y < 0 || x >= EFB_W || y >= EFB_H) return 0;
    peekSnapshot(false);
    const uint8_t* p = s_peekBuf[0] + (size_t(y) * EFB_W + x) * 4;
    return (uint32_t(p[3]) << 24) | (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
}

uint32_t peekZImpl(int x, int y) {
    if (!s_ready || x < 0 || y < 0 || x >= EFB_W || y >= EFB_H) return 0xFFFFFFu;
    peekSnapshot(true);
    const uint8_t* p = s_peekBuf[1] + (size_t(y) * EFB_W + x) * 4;
    return (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
}

// ------------------------------------------------------------------ device init
static bool initDisplay() {
    CellVideoOutState state;
    memset(&state, 0, sizeof(state));
    if (cellVideoOutGetState(CELL_VIDEO_OUT_PRIMARY, 0, &state) != CELL_OK) return false;
    CellVideoOutResolution res;
    memset(&res, 0, sizeof(res));
    if (cellVideoOutGetResolution(state.displayMode.resolutionId, &res) != CELL_OK) return false;
    g_dispW = res.width ? res.width : 1280;
    g_dispH = res.height ? res.height : 720;
    if (g_dispW < 640 || g_dispH < 480) {
        g_dispW = 1280;
        g_dispH = 720;
    }
    g_dispPitch = (g_dispW * 4 + 63) & ~63u;
    CellVideoOutConfiguration vc;
    memset(&vc, 0, sizeof(vc));
    vc.resolutionId = state.displayMode.resolutionId;
    vc.format = CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8R8G8B8;
    vc.pitch = g_dispPitch;
    if (cellVideoOutConfigure(CELL_VIDEO_OUT_PRIMARY, &vc, NULL, 0) != CELL_OK) return false;
    cellGcmSetFlipMode(CELL_GCM_DISPLAY_VSYNC);
    return true;
}

static bool loadShaderBin(const ShaderBin& bin, CGprogram& progOut, void** ucodeOut, bool isFp, uint32_t& offsetOut) {
    progOut = (CGprogram)(const void*)bin.start;
    if (!progOut) return false;
    cellGcmCgInitProgram(progOut);
    void* ucode = 0;
    uint32_t usize = 0;
    cellGcmCgGetUCode(progOut, &ucode, &usize);
    if (!ucode || !usize) return false;
    if (isFp) {
        void* cpuPtr = 0;
        offsetOut = allocFixed(usize + 4096, 64, &cpuPtr);
        if (cpuPtr) memcpy(cpuPtr, ucode, usize);
        *ucodeOut = cpuPtr;
    } else {
        *ucodeOut = ucode;
        offsetOut = 0;
    }
    return true;
}

static bool gxInitDevice() {
    if (s_ready) return true;
    void* host = memalign(1024 * 1024, 1024 * 1024);
    if (!host) return false;
    if (cellGcmInit(0x10000, 1024 * 1024, host) != CELL_OK) return false;
    CellGcmConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cellGcmGetConfiguration(&cfg);
    s_localBase = uint32_t(uintptr_t(cfg.localAddress));
    s_localSize = uint32_t(cfg.localSize);
    s_localOffset = 0;
    if (!initDisplay()) {
        logmsg("[rsx] display init failed");
        return false;
    }
    // Fixed surfaces first (below the texture bump base).
    g_efbColorPitch = (EFB_W * 4 + 63) & ~63u;
    g_efbDepthPitch = g_efbColorPitch;
    g_efbColorOffset = allocFixed(g_efbColorPitch * EFB_H, 1024, 0);
    g_efbDepthOffset = allocFixed(g_efbDepthPitch * EFB_H, 1024, 0);
    const uint32_t dispSize = g_dispPitch * g_dispH;
    g_dispColorOffset[0] = allocFixed(dispSize, 1024, 0);
    g_dispColorOffset[1] = allocFixed(dispSize, 1024, 0);
    for (int i = 0; i < 2; i++) cellGcmSetDisplayBuffer(uint32_t(i), g_dispColorOffset[i], g_dispPitch, g_dispW, g_dispH);

    // Shaders.
    {
        uint32_t dummy = 0;
        loadShaderBin(binOf(&_binary_lm_vs_vpo_start, &_binary_lm_vs_vpo_end), g_vsProg, &g_vsUcode, false, dummy);
        loadShaderBin(binOf(&_binary_blit_vs_vpo_start, &_binary_blit_vs_vpo_end), g_blitVs, &g_blitVsUcode, false, dummy);
        loadShaderBin(binOf(&_binary_blit_fp_fpo_start, &_binary_blit_fp_fpo_end), g_blitFp, (void**)0, true, g_blitFpOffset);
        loadShaderBin(binOf(&_binary_clear_fp_fpo_start, &_binary_clear_fp_fpo_end), g_clearFp, (void**)0, true, g_clearFpOffset);
        loadShaderBin(binOf(&_binary_depthpack_fp_fpo_start, &_binary_depthpack_fp_fpo_end), g_depthFp, (void**)0, true, g_depthFpOffset);
    }
    struct VarDef {
        int stages;
        bool ind;
        const uint32_t *s, *e;
    };
    const VarDef vars[] = {
        {1, false, &_binary_lm_fp1_0_fpo_start, &_binary_lm_fp1_0_fpo_end},
        {2, false, &_binary_lm_fp2_0_fpo_start, &_binary_lm_fp2_0_fpo_end},
        {3, false, &_binary_lm_fp3_0_fpo_start, &_binary_lm_fp3_0_fpo_end},
        {4, false, &_binary_lm_fp4_0_fpo_start, &_binary_lm_fp4_0_fpo_end},
        {6, false, &_binary_lm_fp6_0_fpo_start, &_binary_lm_fp6_0_fpo_end},
        {8, false, &_binary_lm_fp8_0_fpo_start, &_binary_lm_fp8_0_fpo_end},
        {1, true, &_binary_lm_fp1_1_fpo_start, &_binary_lm_fp1_1_fpo_end},
        {2, true, &_binary_lm_fp2_1_fpo_start, &_binary_lm_fp2_1_fpo_end},
        {3, true, &_binary_lm_fp3_1_fpo_start, &_binary_lm_fp3_1_fpo_end},
        {4, true, &_binary_lm_fp4_1_fpo_start, &_binary_lm_fp4_1_fpo_end},
    };
    for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
        FpProg& p = g_fpProgs[g_fpProgCount];
        if (loadFpProg(p, binOf(vars[i].s, vars[i].e), vars[i].stages, vars[i].ind))
            g_fpProgCount++;
    }
    if (!g_vsProg || g_fpProgCount == 0) {
        logmsg("[rsx] shader load failed (vs %p, fp variants %d)", (void*)g_vsProg, g_fpProgCount);
        return false;
    }
    g_blitTexUnit = paramUnit(g_blitFp, "u_tex", 0);
    g_depthUnit = paramUnit(g_depthFp, "u_tex", 1);
    g_clearUnit = paramUnit(g_clearFp, "u_color", 0);

    s_localTexBase = s_localOffset;

    // Main-memory buffers: blit verts (rewritten per blit), peek readback surfaces.
    g_blitVerts = (float*)memalign(1024, 4096);
    if (!g_blitVerts) return false;
    if (cellGcmAddressToOffset(g_blitVerts, &g_blitVertsOffset) != CELL_OK) return false;
    s_peekBuf[0] = (uint8_t*)memalign(1024, size_t(EFB_W) * EFB_H * 4);
    s_peekBuf[1] = (uint8_t*)memalign(1024, size_t(EFB_W) * EFB_H * 4);
    s_peekSurfOff = (uint32_t*)malloc(2 * sizeof(uint32_t));
    if (!s_peekBuf[0] || !s_peekBuf[1] || !s_peekSurfOff) return false;
    cellGcmAddressToOffset(s_peekBuf[0], &s_peekSurfOff[0]);
    cellGcmAddressToOffset(s_peekBuf[1], &s_peekSurfOff[1]);

    rsxTexInit();
    rsxWhiteTex();
    setEfbSurface();
    cellGcmSetColorMask(CELL_GCM_COLOR_MASK_R | CELL_GCM_COLOR_MASK_G | CELL_GCM_COLOR_MASK_B | CELL_GCM_COLOR_MASK_A);
    cellGcmFinish(1);
    s_ready = true;
    lm_log("[rsx] ready: local %u KiB, display %ux%u, %d fp variants", s_localSize >> 10, g_dispW, g_dispH, g_fpProgCount);
    return true;
}

bool initDevice() { return gxInitDevice(); }
bool deviceReady() { return s_ready; }
void noteWidescreen() {
    // v1: the EFB stays 640x528 and the present letterboxes it (4:3 picture). Hor+ widening (the
    // Xbox back end's per-draw x-map) is a later step; the game must not widen its camera here.
    if (!s_wide) {
        s_wide = true;
        logmsg("[rsx] widescreen requested: letterboxed 4:3 present in v1");
    }
}
uint32_t efbGeneration() { return s_efbGen; }
void bumpEfbGen() { s_efbGen++; }

}  // namespace rsx

// ------------------------------------------------------------------ gx-internal entry points
bool rendererReady() { return rsx::deviceReady(); }
float efbScale() { return 1.0f; }
void rendererInit(float) { rsx::initDevice(); }

void textureInvalidateAll() {
    rsx::gpuFinish();  // queued draws may still read the textures being dropped
    rsx::rsxTexInvalidateAll();
}
void textureInvalidateRange(const void* ptr, uint32_t size) { rsx::rsxTexInvalidateRange(ptr, size); }
void textureCpuWrote(const void* ptr, uint32_t size) { rsx::rsxTexInvalidateRange(ptr, size); }

// Display-list arena: disabled in v1 (runs are copied into each batch, as with SMS_XE_ARENA=0).
bool arenaEnabled() { return false; }
uint32_t arenaGeneration() { return 0; }
bool arenaUpload(const uint8_t*, uint32_t, uint32_t, const uint32_t*, uint32_t, ArenaRef&) { return false; }
void appendArena(PrimClass, uint32_t, uint32_t, const ArenaRef&, uint32_t, uint32_t, const uint8_t*) {}
bool batchUsesArena() { return false; }
bool platformGeometryShaders() { return false; }

// Trace stubs (gx_trace.cpp is not part of this port).
FILE* traceFile() { return 0; }
void traceNoteBegin() {}
void traceNoteProjection(const float*) {}

// Pixel metrics: GXClearPixMetric/GXReadPixMetric. Luigi's Mansion does not rely on counts
// (no occlusion reads in the title/rooms flow); answer 0 rather than stall.
void pixMetricClear() {
    static bool warned = false;
    if (!warned) {
        warned = true;
        logmsg("[rsx] pixel metrics not implemented (reads return 0)");
    }
}
uint32_t pixMetricRead() { return 0; }

// (gx::GXPC_SetMemBase is defined by gx_fifo.cpp, which owns the memory window.)

// The game's GXCopyDisp has run (hle_gx.cpp): on the threaded Xbox back end this wakes the render
// thread; here the present already happened in executeCopy, so there is nothing to do.
void xeGameDisplayCopy() {}

}  // namespace gx

extern "C" {

int GXPC_InitAuto(float) {
    return gx::rsx::initDevice() ? 1 : 0;
}

uint32_t GXPC_FrameCount(void) { return gx::g_displayFrames; }

void GXPC_SetWidescreen(float) { gx::rsx::noteWidescreen(); }
float GXPC_GetWidescreen(void) { return 1.0f; }
float GXPC_ApplyWidescreen(void) { return 1.0f; }

void GXPC_InvalidateRange(const void* ptr, uint32_t size) {
    gx::rsx::rsxTexInvalidateRange(ptr, size);
}

// Widescreen shadow pass (hle_widescreen.cpp): v1 presents a letterboxed 4:3 picture, so the
// flag is recorded only (the Xbox back end's x-map used it to keep shadow maps un-widened).
static bool s_shadowPass = false;
void GXPC_SetShadowPass(int on) { s_shadowPass = on != 0; }

}  // extern "C"
