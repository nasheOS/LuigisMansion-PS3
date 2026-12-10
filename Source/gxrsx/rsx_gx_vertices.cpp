// The vertex batch and draws of the RSX back end: primitive accumulation (the contract of
// gx_internal.h, as in xe_gx_render.cpp), the XF transform on the PPU (position/normal matrices,
// GX lighting, texgen, projection — the CPU mirror of xe_gx_hlsl.cpp's vertex shader), pipeline
// state (applyState, mirroring xe_gx_render.cpp), the uber-shader const upload, EFB copies and
// the FIFO entry points executeCopy/peekColor/peekZ.
#include "rsx_gx.h"
#include "../runtime/log.h"
#include "gx_internal.h"
#include "sms_gx/gx_pc.h"
#include <cell/gcm.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

using namespace cell::Gcm;

namespace gx {

namespace rsx {
namespace {

enum { kMaxBatchVerts = 60000, kChunkVerts = 65536, kChunkIdx = 262144, kChunks = 4 };
enum { kOutFloats = 44 };  // pos4 + clr0/1 (4+4) + tex0..7 (8*4)

std::vector<uint8_t> s_bdata;     // packed batch vertices
std::vector<uint16_t> s_bidx;     // batch indices
uint32_t s_bcount = 0;
uint32_t s_bfmt = 0, s_bstride = 0;
PrimClass s_bclass = PRIM_TRIS;

// Transformed-vertex ring in main memory: one chunk per in-flight draw batch.
struct Chunk {
    float* verts;      // kChunkVerts * kOutFloats
    uint16_t* idx;     // kChunkIdx
    uint32_t vertsOff, idxOff;  // GCM offsets (main)
};
Chunk s_chunks[kChunks];
int s_chunkNext = 0;
bool s_chunksInit = false;

uint8_t* s_copySurf = 0;         // EFB-copy readback surface (main, ow x oh RGBA rows)
uint32_t s_copySurfPitch = 0;
uint32_t s_copySurfOff = 0;

bool batchEmpty() { return s_bcount == 0 && s_bidx.empty(); }
void resetBatch() {
    s_bdata.clear();
    s_bidx.clear();
    s_bcount = 0;
}

float xff(uint32_t r) {
    float f;
    memcpy(&f, &g.xfReg[r], 4);
    return f;
}
float xfF(uint32_t w) {
    float f;
    memcpy(&f, &g.xfMem[w], 4);
    return f;
}
float sext11(uint32_t v) { return float(int32_t(v << 21) >> 21); }

// XF matrix rows — posMat at xfMem[idx*4] words, nrmMat at 0x400+idx*3, postMat at 0x500+pt*4.
// xfMem holds float bits in u32 words (big-endian target: the bits read back as the float).
inline void mat3x4(const uint32_t* mw, const float* v3, float w, float* o) {
    const float* m = reinterpret_cast<const float*>(mw);
    o[0] = m[0] * v3[0] + m[1] * v3[1] + m[2] * v3[2] + m[3] * w;
    o[1] = m[4] * v3[0] + m[5] * v3[1] + m[6] * v3[2] + m[7] * w;
    o[2] = m[8] * v3[0] + m[9] * v3[1] + m[10] * v3[2] + m[11] * w;
}
inline float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
inline float len3(const float* a) { return sqrtf(dot3(a, a)); }

// One GX light's rows in xfMem (light l at 0x600 + l*16 words: colour word3..., A, K, pos, dir).
inline void lightColor(int l, float* o4) {
    const uint32_t* w = &g.xfMem[0x600 + l * 16];
    o4[0] = float((w[3] >> 24) & 255) / 255.0f;
    o4[1] = float((w[3] >> 16) & 255) / 255.0f;
    o4[2] = float((w[3] >> 8) & 255) / 255.0f;
    o4[3] = float(w[3] & 255) / 255.0f;
}
inline void lightRow(int l, int k, float* o3) {  // k: 1 A, 2 K, 3 position, 4 direction
    const float* w = reinterpret_cast<const float*>(&g.xfMem[0x600 + l * 16 + 4 + 3 * (k - 1)]);
    o3[0] = w[0];
    o3[1] = w[1];
    o3[2] = w[2];
}

// The CPU mirror of xe_gx_hlsl.cpp's emitLight: adds light l's contribution to lsum (rgb and a).
inline void emitLightCpu(uint32_t ctrl, int l, const float* N, const float* vpos, float* lsumRgb, float* lsumA) {
    const uint32_t diff = (ctrl >> 7) & 3;
    const bool attn = ((ctrl >> 9) & 1) != 0, spot = ((ctrl >> 10) & 1) != 0;
    float col[4];
    lightColor(l, col);
    float L[3], dfn;
    float att = 1.0f;
    if (!attn) {
        float pos[3];
        lightRow(l, 3, pos);
        L[0] = pos[0] - vpos[0];
        L[1] = pos[1] - vpos[1];
        L[2] = pos[2] - vpos[2];
        const float len = len3(L);
        if (len > 0.0f) {
            L[0] /= len;
            L[1] /= len;
            L[2] /= len;
        }
        const float nl = dot3(N, L);
        dfn = diff == 0 ? 1.0f : diff == 1 ? nl : (nl > 0.0f ? nl : 0.0f);
    } else if (spot) {
        float pos[3], dir[3], a[3], k[3];
        lightRow(l, 3, pos);
        lightRow(l, 4, dir);
        lightRow(l, 1, a);
        lightRow(l, 2, k);
        L[0] = pos[0] - vpos[0];
        L[1] = pos[1] - vpos[1];
        L[2] = pos[2] - vpos[2];
        const float d2 = dot3(L, L);
        const float d = sqrtf(d2);
        if (d > 0.0f) {
            L[0] /= d;
            L[1] /= d;
            L[2] /= d;
        }
        float cs = dot3(L, dir);
        if (cs < 0.0f) cs = 0.0f;
        const float atNum = a[0] + a[1] * cs + a[2] * cs * cs;
        float den = k[0] + k[1] * d + k[2] * d2;
        if (den < 1e-30f) den = 1e-30f;
        att = (atNum > 0.0f ? atNum : 0.0f) / den;
        const float nl = dot3(N, L);
        dfn = diff == 0 ? 1.0f : diff == 1 ? nl : (nl > 0.0f ? nl : 0.0f);
    } else {
        float pos[3], dir[3], a[3], k[3];
        lightRow(l, 4, dir);
        lightRow(l, 3, pos);
        lightRow(l, 1, a);
        lightRow(l, 2, k);
        const float len = len3(dir);
        if (len > 0.0f) {
            L[0] = dir[0] / len;
            L[1] = dir[1] / len;
            L[2] = dir[2] / len;
        } else {
            L[0] = L[1] = L[2] = 0.0f;
        }
        const float nl = dot3(N, L);
        float t = 0.0f;
        if (nl > 0.0f) {
            t = dot3(N, pos);
            if (t < 0.0f) t = 0.0f;
        }
        const float atNum = a[0] + a[1] * t + a[2] * t * t;
        float den = k[0] + k[1] * t + k[2] * t * t;
        if (den < 1e-30f) den = 1e-30f;
        att = (atNum > 0.0f ? atNum : 0.0f) / den;
        dfn = diff == 0 ? 1.0f : diff == 1 ? nl : (nl > 0.0f ? nl : 0.0f);
    }
    const float f = att * dfn;
    lsumRgb[0] += f * col[0];
    lsumRgb[1] += f * col[1];
    lsumRgb[2] += f * col[2];
    *lsumA += f * col[3];
}

// Full lit colour for channel c (mirror of genVS's per-channel block).
inline void litChannel(int c, uint32_t cc, uint32_t ac, uint32_t numChans, const float* vertClr4, const float* N,
                       const float* vpos, const float* amb0, const float* amb1, const float* mat0,
                       const float* mat1, float* out4) {
    if (uint32_t(c) >= numChans) {
        out4[0] = out4[1] = out4[2] = out4[3] = 0.0f;
        return;
    }
    for (int part = 0; part < 2; part++) {
        const uint32_t ctrl = part ? ac : cc;
        const float* mat = (ctrl & 1) ? vertClr4 : (c ? mat1 : mat0);
        float dst[4];
        dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
        if (ctrl & 2) {
            const float* amb = (ctrl & 64) ? vertClr4 : (c ? amb1 : amb0);
            float lsumRgb[3] = {amb[0], amb[1], amb[2]};
            float lsumA = amb[3];
            const uint32_t mask = ((ctrl >> 2) & 15) | ((ctrl >> 11) & 15) << 4;
            for (int l = 0; l < 8; l++)
                if (mask & (1u << l)) emitLightCpu(ctrl, l, N, vpos, lsumRgb, &lsumA);
            dst[0] = mat[0] * (lsumRgb[0] > 1.0f ? 1.0f : lsumRgb[0] > 0.0f ? lsumRgb[0] : 0.0f);
            dst[1] = mat[1] * (lsumRgb[1] > 1.0f ? 1.0f : lsumRgb[1] > 0.0f ? lsumRgb[1] : 0.0f);
            dst[2] = mat[2] * (lsumRgb[2] > 1.0f ? 1.0f : lsumRgb[2] > 0.0f ? lsumRgb[2] : 0.0f);
            dst[3] = mat[3] * (lsumA > 1.0f ? 1.0f : lsumA > 0.0f ? lsumA : 0.0f);
        } else {
            dst[0] = mat[0];
            dst[1] = mat[1];
            dst[2] = mat[2];
            dst[3] = mat[3];
        }
        if (part == 0) {
            out4[0] = dst[0];
            out4[1] = dst[1];
            out4[2] = dst[2];
        } else {
            out4[3] = dst[3];
        }
    }
}

// ------------------------------------------------------------------ pipeline state (applyState)
static const uint32_t kCmpGcm[8] = {CELL_GCM_NEVER, CELL_GCM_LESS, CELL_GCM_EQUAL, CELL_GCM_LEQUAL,
                                    CELL_GCM_GREATER, CELL_GCM_NOTEQUAL, CELL_GCM_GEQUAL, CELL_GCM_ALWAYS};
static const uint16_t kSrcF[8] = {CELL_GCM_ZERO, CELL_GCM_ONE, CELL_GCM_DST_COLOR, CELL_GCM_ONE_MINUS_DST_COLOR,
                                  CELL_GCM_SRC_ALPHA, CELL_GCM_ONE_MINUS_SRC_ALPHA, CELL_GCM_DST_ALPHA,
                                  CELL_GCM_ONE_MINUS_DST_ALPHA};
static const uint16_t kDstF[8] = {CELL_GCM_ZERO, CELL_GCM_ONE, CELL_GCM_SRC_COLOR, CELL_GCM_ONE_MINUS_SRC_COLOR,
                                  CELL_GCM_SRC_ALPHA, CELL_GCM_ONE_MINUS_SRC_ALPHA, CELL_GCM_DST_ALPHA,
                                  CELL_GCM_ONE_MINUS_DST_ALPHA};

static bool applyState() {
    const uint32_t tl = g.bp[BP_SCISSOR_TL], br = g.bp[BP_SCISSOR_BR];
    const int top = int(tl & 0x7FF) - 342, left = int((tl >> 12) & 0x7FF) - 342;
    const int bottom = int(br & 0x7FF) - 342, right = int((br >> 12) & 0x7FF) - 342;
    int sx0 = left < 0 ? 0 : left, sy0 = top < 0 ? 0 : top;
    int sx1 = right + 1 > EFB_W ? EFB_W : right + 1, sy1 = bottom + 1 > EFB_H ? EFB_H : bottom + 1;
    if (sx1 <= sx0 || sy1 <= sy0) return false;
    cellGcmSetScissor(uint16_t(sx0), uint16_t(sy0), uint16_t(sx1 - sx0), uint16_t(sy1 - sy0));

    const uint32_t cull = (g.bp[BP_GENMODE] >> 14) & 3;
    if (s_bclass == PRIM_TRIS && cull == 3) return false;
    cellGcmSetFrontFace(CELL_GCM_CW);  // GX front faces are clockwise on screen
    if (s_bclass != PRIM_TRIS || cull == 0) {
        cellGcmSetCullFaceEnable(CELL_GCM_FALSE);
    } else {
        cellGcmSetCullFaceEnable(CELL_GCM_TRUE);
        cellGcmSetCullFace(cull == 1 ? CELL_GCM_BACK : CELL_GCM_FRONT);
    }

    const uint32_t z = g.bp[BP_ZMODE];
    cellGcmSetDepthTestEnable((z & 1) ? CELL_GCM_TRUE : CELL_GCM_FALSE);
    cellGcmSetDepthFunc(kCmpGcm[(z >> 1) & 7]);
    cellGcmSetDepthMask((z & 1) && ((z >> 4) & 1) ? CELL_GCM_TRUE : CELL_GCM_FALSE);

    const uint32_t pix = g.bp[BP_PE_CONTROL] & 7;
    const bool hasAlpha = pix == 1;
    const uint32_t cm = g.bp[BP_CMODE0], cm1 = g.bp[BP_CMODE1];
    const bool colorUpd = (cm >> 3) & 1, alphaUpd = ((cm >> 4) & 1) != 0 && hasAlpha;
    const bool dstAlpha = ((cm1 >> 8) & 1) != 0;
    uint32_t mask = 0;
    if (colorUpd) mask |= CELL_GCM_COLOR_MASK_R | CELL_GCM_COLOR_MASK_G | CELL_GCM_COLOR_MASK_B;
    if (alphaUpd || (dstAlpha && hasAlpha)) mask |= CELL_GCM_COLOR_MASK_A;
    cellGcmSetColorMask(mask);
    cellGcmSetColorMaskMrt(0);

    uint16_t aSrc = CELL_GCM_ONE, aDst = CELL_GCM_ZERO;
    bool blend = false;
    uint16_t sF = CELL_GCM_ONE, dF = CELL_GCM_ZERO;
    uint16_t eqC = CELL_GCM_FUNC_ADD, eqA = CELL_GCM_FUNC_ADD;
    if (dstAlpha) {
        const uint32_t a = cm1 & 0xFF;
        cellGcmSetBlendColor(a << 24, 0);
        aSrc = CELL_GCM_CONSTANT_ALPHA;
    }
    if (cm & 1) {
        blend = true;
        if ((cm >> 11) & 1) {  // subtract: destination minus source, factors ignored (both one)
            eqC = CELL_GCM_FUNC_REVERSE_SUBTRACT;
            sF = dF = CELL_GCM_ONE;
            if (!dstAlpha) {
                eqA = CELL_GCM_FUNC_REVERSE_SUBTRACT;
                aSrc = aDst = CELL_GCM_ONE;
            }
        } else {
            sF = kSrcF[(cm >> 8) & 7];
            dF = kDstF[(cm >> 5) & 7];
            if (!dstAlpha) {
                aSrc = sF;
                aDst = dF;
            }
        }
    } else if (dstAlpha) {
        blend = true;
    }
    if (!(cm & 1) && ((cm >> 1) & 1)) {  // logic ops: drawn as copies, logged once (as xe)
        static uint32_t seen = 0;
        const uint32_t lop = (cm >> 12) & 15;
        if (!(seen & (1u << lop))) {
            seen |= 1u << lop;
            logmsg("[rsx] logic op %u drawn as a copy (frame %u)", lop, g_displayFrames);
        }
    }
    cellGcmSetBlendEnable(blend ? CELL_GCM_TRUE : CELL_GCM_FALSE);
    if (blend) {
        cellGcmSetBlendEquation(eqC, eqA);
        cellGcmSetBlendFunc(sF, dF, aSrc, aDst);
    }

    const uint32_t lp = g.bp[BP_LPSIZE];
    float pt = float((lp >> 8) & 0xFF) / 6.0f;
    if (pt < 1.0f) pt = 1.0f;
    cellGcmSetPointSize(pt);
    uint32_t lw = lp & 0xFF;
    lw = (lw + 3) / 6;
    if (lw < 1) lw = 1;
    cellGcmSetLineWidth(lw);

    // Viewport from the XF regs (window = offset + scale * NDC, as derived from xe's VS mapping).
    float scale[4], offset[4];
    scale[0] = xff(XFR_VIEWPORT);
    scale[1] = xff(XFR_VIEWPORT + 1);
    scale[2] = xff(XFR_VIEWPORT + 2) / 16777215.0f;
    scale[3] = 0.0f;
    offset[0] = xff(XFR_VIEWPORT + 3) - 342.0f;
    offset[1] = xff(XFR_VIEWPORT + 4) - 342.0f;
    offset[2] = xff(XFR_VIEWPORT + 5) / 16777215.0f;
    offset[3] = 0.0f;
    cellGcmSetViewport(0, 0, EFB_W, EFB_H, 0.0f, 1.0f, scale, offset);
    return true;
}

// Z texture REPLACE with a uniform depth (xe's zTextureDepth): the depth every pixel gets, -1 = none.
static float zTextureDepth() {
    const uint32_t zt = g.bp[BP_ZTEX2], op = (zt >> 2) & 3, fmt = zt & 3;
    if (op == 0) return -1.0f;
    const uint32_t last = (g.bp[BP_GENMODE] >> 10) & 15;
    const uint32_t ord = (g.bp[BP_TREF + (last >> 1)] >> ((last & 1) * 12)) & 0x3FF;
    const int map = int(ord & 7);
    const uint32_t img0 = g.bp[bpTexReg(BP_TX_IMAGE0, map)];
    const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1;
    const uint8_t* p = g.texImage[map];
    if (op == 2 && fmt == 2 && ((ord >> 6) & 1) && p && (w & 3) == 0 && (h & 3) == 0 && w * h <= 64 * 64) {
        const uint32_t blocks = (w / 4) * (h / 4);
        const uint32_t v = uint32_t(p[1]) << 16 | uint32_t(p[32]) << 8 | p[33];
        bool same = true;
        for (uint32_t b = 0; b < blocks && same; b++) {
            const uint8_t* q = p + b * 64;
            for (int i = 0; i < 16 && same; i++)
                same = (uint32_t(q[2 * i + 1]) << 16 | uint32_t(q[32 + 2 * i]) << 8 | q[33 + 2 * i]) == v;
        }
        if (same) {
            const uint32_t z = (v + (g.bp[BP_ZTEX_BIAS] & 0xFFFFFF)) & 0xFFFFFF;
            return float(z) / 16777215.0f;
        }
    }
    static bool warned = false;
    if (!warned) {
        warned = true;
        logmsg("[rsx] Z texture op %u format %u not supported (drawn with its own depth)", op, fmt);
    }
    return -1.0f;
}

// ------------------------------------------------------------------ uber-shader consts
static float konstComp(int sel4, int comp) {  // konst[sel4] component (0 R,1 G,2 B,3 A), 255-space
    const uint32_t ra = g.kreg[2 * sel4], bg = g.kreg[2 * sel4 + 1];
    switch (comp) {
    case 0: return float(ra & 0xFF);
    case 1: return float((bg >> 12) & 0xFF);
    case 2: return float(bg & 0xFF);
    default: return float((ra >> 12) & 0xFF);
    }
}
static const int kKonst8[8] = {255, 223, 191, 159, 127, 95, 63, 31};
// xe's konstExpr evaluated on the CPU: rgb floats (255-space) and a.
static void konstEval(uint32_t sel, bool alpha, float* out3) {
    if (sel < 8) {
        const float v = float(kKonst8[sel]);
        out3[0] = out3[1] = out3[2] = v;  // alpha callers use out3[0]
        return;
    }
    if (!alpha && sel >= 12 && sel < 16) {
        const int k = int(sel) - 12;
        out3[0] = konstComp(k, 0);
        out3[1] = konstComp(k, 1);
        out3[2] = konstComp(k, 2);
        return;
    }
    if (sel >= 16) {
        const int comp = int((sel - 16) >> 2);
        const float v = konstComp(int(sel & 3), comp);
        out3[0] = out3[1] = out3[2] = v;
        return;
    }
    out3[0] = out3[1] = out3[2] = alpha ? 255.0f : 255.0f;
}

static float fogFl(uint32_t r) {
    uint32_t bits = ((r >> 19) & 1) << 31 | ((r >> 11) & 0xFF) << 23 | (r & 0x7FF) << 12;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// Build the packed const block for the current draw into prog->constBase.
static void buildFpConsts(FpProg& prog, const float texW[8], const float texH[8], const RsxTex* stageTex[8]) {
    const int stages = prog.numStages;
    float* pc = prog.constBase;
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

    // tevreg[4] (same conversion as xe's PC_TEVREG upload).
    for (int i = 0; i < 4; i++) {
        const uint32_t ra = g.bp[BP_TEV_REG + 2 * i], bg = g.bp[BP_TEV_REG + 2 * i + 1];
        float* o = pc + i * 4;
        o[0] = sext11(ra & 0x7FF);
        o[1] = sext11((bg >> 12) & 0x7FF);
        o[2] = sext11(bg & 0x7FF);
        o[3] = sext11((ra >> 12) & 0x7FF);
    }
    // fog + alpharef + compare masks.
    {
        const uint32_t f0 = g.bp[BP_FOG0], f1 = g.bp[BP_FOG1], f2 = g.bp[BP_FOG2], f3 = g.bp[BP_FOG3];
        const int bs = int(f2 & 31);
        float* o = pc + 4 * 4;
        o[0] = ldexpf(fogFl(f0), bs);
        o[1] = ldexpf(float(f1 & 0xFFFFFF) / 8388638.0f, bs - 1);
        o[2] = fogFl(f3);
        o[3] = float((f3 >> 20) & 1);
        const uint32_t fc = g.bp[BP_FOG_COLOR];
        o = pc + 5 * 4;
        o[0] = float((fc >> 16) & 255) / 255.0f;
        o[1] = float((fc >> 8) & 255) / 255.0f;
        o[2] = float(fc & 255) / 255.0f;
        o[3] = 1.0f;
        const uint32_t fogType = (f3 >> 21) & 7;
        float* fs = pc + 6 * 4;
        memset(fs, 0, 32);
        fs[fogType] = 1.0f;
        const uint32_t ac = g.bp[BP_ALPHACOMPARE];
        float* ar = pc + 8 * 4;
        ar[0] = float(ac & 0xFF);
        ar[1] = float((ac >> 8) & 0xFF);
        ar[2] = ar[3] = 0.0f;
        // Compare funcs (xe ops table: 0 never, 1 <, 2 ==, 3 <=, 4 >, 5 !=, 6 >=, 7 always):
        // mask order in the shader is (lt, eq, le, gt, ne, ge). NEVER = no masks, ALWAYS = gt
        // against ref-1 (d > 0 always).
        const uint32_t c0 = (ac >> 16) & 7, c1 = (ac >> 19) & 7, aop = (ac >> 22) & 3;
        float* acmp = pc + 9 * 4;
        memset(acmp, 0, 16 * 4);
        const int funcSlot[8] = {-1, 0, 1, 2, 3, 4, 5, -2};  // -> (lt,eq,le,gt,ne,ge) index, -1 never, -2 always
        const int f0s = funcSlot[c0], f1s = funcSlot[c1];
        if (f0s == -2) {
            ar[0] = -1000.0f;
            if (f0s == -2) acmp[3] = 1.0f;
        } else if (f0s >= 0) {
            acmp[f0s] = 1.0f;
        }
        if (f1s == -2) {
            ar[1] = -1000.0f;
            acmp[11] = 1.0f;  // gt mask of compare 1 (masks at 8..13: lt,eq,le,gt,ne,ge)
        } else if (f1s >= 0) {
            acmp[8 + f1s] = 1.0f;
        }
        float* ao = pc + 13 * 4;
        ao[0] = ao[1] = ao[2] = ao[3] = 0.0f;
        // xe: op 0 AND, 1 OR, 2 XOR(!=), 3 EQ(==); shader computes and/or/xor/eq in x/y/z/w.
        ao[aop] = 1.0f;
    }

    const uint32_t gen = g.bp[BP_GENMODE];
    const uint32_t nstReal = ((gen >> 10) & 15) + 1;
    (void)nstReal;
    for (int st = 0; st < stages; st++) {
        const uint32_t ce = g.bp[BP_TEV_COLOR_ENV + 2 * st] & 0xFFFFFF;
        const uint32_t ae = g.bp[BP_TEV_COLOR_ENV + 2 * st + 1] & 0xFFFFFF;
        const uint32_t ord = (g.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
        const uint32_t ks = g.bp[BP_TEV_KSEL + (st >> 1)];
        const uint32_t ksel = (st & 1) ? ((ks >> 14) & 0x3FF) : ((ks >> 4) & 0x3FF);
        const uint32_t map = ord & 7, coord = (ord >> 3) & 7, en = (ord >> 6) & 1, chan = (ord >> 7) & 7;
        // Swaps per xe buildKey: swap[t] from BP_TEV_KSEL rows 2t/2t+1 low nibbles.
        const uint32_t swapRas = (g.bp[BP_TEV_KSEL + 2 * (ae & 3)] & 15) | ((g.bp[BP_TEV_KSEL + 2 * (ae & 3) + 1] & 15) << 4);
        const uint32_t swapTex = (g.bp[BP_TEV_KSEL + 2 * ((ae >> 2) & 3)] & 15) | ((g.bp[BP_TEV_KSEL + 2 * ((ae >> 2) & 3) + 1] & 15) << 4);

        // konst (255-space): colour konst from ksel low 5 bits, alpha from high 5.
        {
            float kc[3], ka[3];
            konstEval(ksel & 31, false, kc);
            konstEval((ksel >> 5) & 31, true, ka);
            float* o = pc + (konstAt + st) * 4;
            o[0] = kc[0];
            o[1] = kc[1];
            o[2] = kc[2];
            o[3] = ka[0];
        }
        // Colour input masks (slots A,B,C,D = bits 12,8,4,0 of ce).
        static const int cslotBits[4] = {12, 8, 4, 0};
        for (int slot = 0; slot < 4; slot++) {
            const uint32_t sel = (ce >> cslotBits[slot]) & 15;
            float* o = pc + (cmAt + st * 16 + slot * 4) * 4;
            memset(o, 0, 64);
            o[sel] = 1.0f;
        }
        // Alpha input masks (slots A,B,C,D = bits 13,10,7,4 of ae).
        static const int aslotBits[4] = {13, 10, 7, 4};
        for (int slot = 0; slot < 4; slot++) {
            const uint32_t sel = (ae >> aslotBits[slot]) & 7;
            float* o = pc + (amAt + st * 8 + slot * 2) * 4;
            memset(o, 0, 32);
            o[sel] = 1.0f;
        }
        // Texcoord + channel one-hots.
        {
            float* o = pc + (tcAt + st * 2) * 4;
            memset(o, 0, 32);
            o[coord] = 1.0f;
            float* ch = pc + (chanAt + st * 2) * 4;
            memset(ch, 0, 32);
            if (chan < 8) ch[chan] = 1.0f;
        }
        // Swizzle packs + tex enable.
        {
            float* o = pc + (swAt + st) * 4;
            const uint32_t rs = swapRas, ts = swapTex;
            o[0] = float((rs & 3) | (((rs >> 2) & 3) << 4) | (((rs >> 4) & 3) << 8) | (((rs >> 6) & 3) << 12));
            o[1] = float((ts & 3) | (((ts >> 2) & 3) << 4) | (((ts >> 4) & 3) << 8) | (((ts >> 6) & 3) << 12));
            o[2] = en ? 1.0f : 0.0f;
            o[3] = 0.0f;
        }
        // Ops.
        const uint32_t biasC = (ce >> 16) & 3, biasA = (ae >> 16) & 3;
        const uint32_t scaleC = (ce >> 20) & 3, scaleA = (ae >> 20) & 3;
        {
            float* o = pc + (s0At + st) * 4;
            o[0] = float(biasC);
            o[1] = float((ce >> 18) & 1);
            o[2] = float((ce >> 19) & 1);
            o[3] = scaleC == 1 ? 2.0f : scaleC == 2 ? 4.0f : scaleC == 3 ? 0.5f : 1.0f;
            float* oa = pc + (s1At + st) * 4;
            oa[0] = float(biasA);
            oa[1] = float((ae >> 18) & 1);
            oa[2] = float((ae >> 19) & 1);
            oa[3] = scaleA == 1 ? 2.0f : scaleA == 2 ? 4.0f : scaleA == 3 ? 0.5f : 1.0f;
            float* oc = pc + (cmpAt + st) * 4;
            oc[0] = float((scaleC << 1) | ((ce >> 18) & 1));
            oc[1] = float((scaleA << 1) | ((ae >> 18) & 1));
            oc[2] = scaleC == 3 && biasC != 3 ? 1.0f : 0.0f;
            oc[3] = scaleA == 3 && biasA != 3 ? 1.0f : 0.0f;
        }
        // Destinations.
        {
            float* o = pc + (destAt + st * 2) * 4;
            memset(o, 0, 16);
            o[(ce >> 22) & 3] = 1.0f;
            float* oa = pc + (destAt + st * 2 + 1) * 4;
            memset(oa, 0, 16);
            oa[(ae >> 22) & 3] = 1.0f;
        }
        // UV scale into the pow2 canvas + wrap modes of this stage's map.
        {
            float* o = pc + (uvsAt + st) * 4;
            const RsxTex* t = stageTex[st];
            o[0] = t && t->pow2w ? float(t->w) / float(t->pow2w) : 1.0f;
            o[1] = t && t->pow2h ? float(t->h) / float(t->pow2h) : 1.0f;
            o[2] = o[3] = 0.0f;
            const SamplerState ss = rsxSamplerState(int(map));
            float* ow = pc + (wrpAt + st) * 4;
            ow[0] = ss.wrapS == 1 || ss.wrapS == 3 ? 1.0f : ss.wrapS == 2 ? 2.0f : 0.0f;
            ow[1] = ss.wrapT == 1 || ss.wrapT == 3 ? 1.0f : ss.wrapT == 2 ? 2.0f : 0.0f;
            ow[2] = ow[3] = 0.0f;
        }
        (void)texW;
        (void)texH;
    }
    if (prog.withInd) {
        const uint32_t gen = g.bp[BP_GENMODE];
        const uint32_t numInd = (gen >> 16) & 7;
        const uint32_t iref = numInd ? g.bp[BP_RAS1_IREF] & 0xFFFFFF : 0;
        static const int fmtMod[4] = {256, 32, 16, 8};
        static const int wrapSize[8] = {0, 256, 128, 64, 32, 16, 0, 0};
        for (int st = 0; st < stages; st++) {
            const uint32_t ind = numInd ? (g.bp[BP_IND_CMD + st] & 0x1FFFFF) : 0;
            float* o0 = pc + (indAt + st * 6 + 0) * 4;
            float* o1 = pc + (indAt + st * 6 + 1) * 4;
            float* o2 = pc + (indAt + st * 6 + 2) * 4;
            float* otc = pc + (indAt + st * 6 + 3) * 4;
            float* otsz = pc + (indAt + st * 6 + 4) * 4;
            float* ob = pc + (indAt + st * 6 + 5) * 4;
            memset(o0, 0, 16);
            memset(o1, 0, 16);
            memset(o2, 0, 16);
            memset(otc, 0, 16);
            memset(otsz, 0, 16);
            memset(ob, 0, 16);
            if (!ind) continue;
            const uint32_t bt = ind & 3, ifmt = (ind >> 2) & 3, bias = (ind >> 4) & 7, bs = (ind >> 7) & 3,
                           mid = (ind >> 9) & 15, sw = (ind >> 13) & 7, tw = (ind >> 16) & 7, fb = (ind >> 20) & 1;
            const int bv = ifmt == 0 ? -128 : 1;
            o0[0] = float(fmtMod[ifmt]);
            o0[1] = (bias & 1) ? float(bv) : 0.0f;
            o0[2] = (bias & 2) ? float(bv) : 0.0f;
            o0[3] = (bias & 4) ? float(bv) : 0.0f;
            o1[0] = bs == 0 ? -1.0f : float(bs - 1);
            o1[1] = float(mid);
            o1[3] = 1.0f;
            o2[0] = sw == 6 ? -1.0f : float(wrapSize[sw]);
            o2[1] = tw == 6 ? -1.0f : float(wrapSize[tw]);
            o2[2] = float(fb);
            if (bt < 4) ob[bt] = 1.0f;
            // Indirect sample texcoord scale: 1/(1<<ss) per axis, times the ind texture's pow2 uv
            // scale (its bind is in stageTex of the ind scenarios via the ind map below).
            const uint32_t indMap = (iref >> (6 * (bt < numInd ? bt : 0))) & 7;
            const uint32_t ss0 = g.bp[BP_RAS1_SS0 + (bt < 2 ? 0 : 1)];  // xe: pair by ind index parity
            const uint32_t ssPair = (g.bp[BP_RAS1_SS0 + (bt < 2 ? 0 : 1)] >> ((bt & 1) * 8)) & 0xFF;
            (void)ss0;
            const RsxTex* indTex = stageTex[0];  // placeholder replaced by caller via indTexOf below
            (void)indTex;
            const float invx = 1.0f / float(1 << (ssPair & 15));
            const float invy = 1.0f / float(1 << ((ssPair >> 4) & 15));
            otc[0] = invx;
            otc[1] = invy;
            (void)indMap;
        }
        // indmtx[6] (xe's G_IND conversion).
        float* io = pc + (indAt + stages * 6) * 4;
        memset(io, 0, 6 * 16);
        for (int m = 0; m < 3; m++) {
            const uint32_t r0 = g.bp[BP_IND_MTX + 3 * m], r1 = g.bp[BP_IND_MTX + 3 * m + 1],
                           r2 = g.bp[BP_IND_MTX + 3 * m + 2];
            const int sc = int(((r0 >> 22) & 3) | ((r1 >> 22) & 3) << 2 | ((r2 >> 22) & 3) << 4) - 17;
            float* row0 = io + (2 * m) * 4;
            float* row1 = row0 + 4;
            row0[0] = sext11(r0 & 0x7FF) / 1024.0f;
            row1[0] = sext11((r0 >> 11) & 0x7FF) / 1024.0f;
            row0[1] = sext11(r1 & 0x7FF) / 1024.0f;
            row1[1] = sext11((r1 >> 11) & 0x7FF) / 1024.0f;
            row0[2] = sext11(r2 & 0x7FF) / 1024.0f;
            row1[2] = sext11((r2 >> 11) & 0x7FF) / 1024.0f;
            row0[3] = float(sc);
            row1[3] = 0.0f;
        }
    }
}

// ------------------------------------------------------------------ transform
struct XfState {
    uint32_t numTexGens, numChans, dualTex;
    uint32_t texgen[8], postF[8];
    float proj[7];
    bool ortho;
    float vp[6];
    float amb0[4], amb1[4], mat0[4], mat1[4];
    uint32_t chanCtrl[4];
    uint8_t defMtx[9];
    float coordScale[8];
};

static void loadXfState(XfState& x, const float texW[8], const float texH[8]) {
    memset(&x, 0, sizeof(x));
    x.numTexGens = g.xfReg[XFR_NUMTEXGENS] & 15;
    if (x.numTexGens > 8) x.numTexGens = 8;
    x.numChans = g.xfReg[XFR_NUMCHANS] & 3;
    x.dualTex = g.xfReg[XFR_DUALTEX] & 1;
    for (uint32_t i = 0; i < x.numTexGens; i++) {
        x.texgen[i] = g.xfReg[XFR_TEXGEN + i];
        if (x.dualTex) x.postF[i] = g.xfReg[XFR_POSTTEX + i] & 0x13F;
    }
    for (int i = 0; i < 7; i++) x.proj[i] = xff(XFR_PROJ + i);
    x.ortho = (g.xfReg[XFR_PROJ + 6] & 1) != 0;
    for (int i = 0; i < 6; i++) x.vp[i] = xff(XFR_VIEWPORT + i);
    x.chanCtrl[0] = g.xfReg[XFR_COLOR0CTRL] & 0x7FFF;
    x.chanCtrl[1] = g.xfReg[XFR_COLOR0CTRL + 1] & 0x7FFF;
    x.chanCtrl[2] = g.xfReg[XFR_ALPHA0CTRL] & 0x7FFF;
    x.chanCtrl[3] = g.xfReg[XFR_ALPHA0CTRL + 1] & 0x7FFF;
    const float* rows[4] = {0, 0, 0, 0};
    (void)rows;
    const uint32_t chanRegs[4] = {g.xfReg[XFR_AMB0], g.xfReg[XFR_AMB0 + 1], g.xfReg[XFR_MAT0],
                                  g.xfReg[XFR_MAT0 + 1]};
    float* dests[4] = {x.amb0, x.amb1, x.mat0, x.mat1};
    for (int i = 0; i < 4; i++) {
        const uint32_t v = chanRegs[i];
        dests[i][0] = float((v >> 24) & 255) / 255.0f;
        dests[i][1] = float((v >> 16) & 255) / 255.0f;
        dests[i][2] = float((v >> 8) & 255) / 255.0f;
        dests[i][3] = float(v & 255) / 255.0f;
    }
    const uint32_t matA = g.xfReg[XFR_MATIDX_A], matB = g.xfReg[XFR_MATIDX_B];
    const uint32_t def[9] = {matA & 63, (matA >> 6) & 63, (matA >> 12) & 63, (matA >> 18) & 63,
                             (matA >> 24) & 63, matB & 63, (matB >> 6) & 63, (matB >> 12) & 63,
                             (matB >> 18) & 63};
    for (int i = 0; i < 9; i++) x.defMtx[i] = uint8_t(def[i]);
    // Manual texcoord scaling (xe's TEXSCALE rule, applied here: texcoords arrive scaled).
    for (int c = 0; c < 8; c++) x.coordScale[c] = 1.0f;
    const uint32_t nst = ((g.bp[BP_GENMODE] >> 10) & 15) + 1;
    for (uint32_t st = 0; st < nst; st++) {
        const uint32_t ord = (g.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
        const uint32_t map = ord & 7, coord = (ord >> 3) & 7;
        if (g.tcManual[coord] && texW[map] > 0) {
            x.coordScale[coord] = float((g.bp[BP_SU_SSIZE + 2 * coord] & 0xFFFF) + 1) / texW[map];
            // y scale differs; xe packs xy separately — the transform applies xy from both regs:
            // store the y ratio in a second pass below via coordScaleY.
        }
    }
    // (coordScaleY folded into the transform via a second array computed there from the same rule.)
}

static float coordScaleYc[8];
static void computeCoordScales(const float texW[8], const float texH[8]) {
    for (int c = 0; c < 8; c++) coordScaleYc[c] = 1.0f;
    const uint32_t nst = ((g.bp[BP_GENMODE] >> 10) & 15) + 1;
    for (uint32_t st = 0; st < nst; st++) {
        const uint32_t ord = (g.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
        const uint32_t map = ord & 7, coord = (ord >> 3) & 7;
        if (g.tcManual[coord] && texH[map] > 0)
            coordScaleYc[coord] = float((g.bp[BP_SU_SSIZE + 2 * coord + 1] & 0xFFFF) + 1) / texH[map];
    }
}

// Transform one packed batch vertex into the RSX layout (44 floats at `o`).
static void transformVertex(const XfState& x, const uint8_t* src, float* o) {
    HostVertex hv;
    unpackVertex(s_bfmt, src, x.defMtx, hv);
    const int pm = hv.mtx[0] & 63;
    float vpos[3];
    mat3x4(&g.xfMem[pm * 4], hv.pos, 1.0f, vpos);
    // Normal (normal matrix rows at 0x400 + pm*3 words).
    float N[3];
    {
        const float* nm = reinterpret_cast<const float*>(&g.xfMem[0x400 + pm * 3]);
        N[0] = nm[0] * hv.nrm[0] + nm[1] * hv.nrm[1] + nm[2] * hv.nrm[2];
        N[1] = nm[3] * hv.nrm[0] + nm[4] * hv.nrm[1] + nm[5] * hv.nrm[2];
        N[2] = nm[6] * hv.nrm[0] + nm[7] * hv.nrm[1] + nm[8] * hv.nrm[2];
        const float len = len3(N);
        if (len3(N) > 0.0f) {
            N[0] /= len;
            N[1] /= len;
            N[2] /= len;
        } else {
            N[0] = 0.0f;
            N[1] = 0.0f;
            N[2] = 1.0f;
        }
    }
    // Lit colours.
    float vc0[4] = {hv.clr[0][0] / 255.0f, hv.clr[0][1] / 255.0f, hv.clr[0][2] / 255.0f, hv.clr[0][3] / 255.0f};
    float vc1[4] = {hv.clr[1][0] / 255.0f, hv.clr[1][1] / 255.0f, hv.clr[1][2] / 255.0f, hv.clr[1][3] / 255.0f};
    float col0[4], col1[4];
    litChannel(0, x.chanCtrl[0], x.chanCtrl[2], x.numChans, vc0, N, vpos, x.amb0, x.amb1, x.mat0, x.mat1, col0);
    litChannel(1, x.chanCtrl[1], x.chanCtrl[3], x.numChans, vc1, N, vpos, x.amb0, x.amb1, x.mat0, x.mat1, col1);
    // Texgen.
    float tcs[8][3];
    static const int miIdx[8] = {1, 2, 3, 4, 5, 6, 7, 8};  // hv.mtx[] index of texcoord i's matrix byte
    for (int i = 0; i < 8; i++) {
        if (uint32_t(i) >= x.numTexGens) {
            tcs[i][0] = hv.tex[i][0];
            tcs[i][1] = hv.tex[i][1];
            tcs[i][2] = 1.0f;
            continue;
        }
        const uint32_t tg = x.texgen[i];
        const uint32_t proj = (tg >> 1) & 1, form = (tg >> 2) & 1, type = (tg >> 4) & 7, row = (tg >> 7) & 31;
        const uint32_t embSrc = (tg >> 12) & 7;
        float sv[4];
        if (row == 0) {
            sv[0] = hv.pos[0]; sv[1] = hv.pos[1]; sv[2] = hv.pos[2]; sv[3] = 1.0f;
        } else if (row == 1) {
            sv[0] = hv.nrm[0]; sv[1] = hv.nrm[1]; sv[2] = hv.nrm[2]; sv[3] = 1.0f;
        } else if (row == 2) {
            sv[0] = vc0[0]; sv[1] = vc0[1]; sv[2] = vc0[2]; sv[3] = vc0[3];
        } else if (row == 3) {
            sv[0] = hv.bin[0]; sv[1] = hv.bin[1]; sv[2] = hv.bin[2]; sv[3] = 1.0f;
        } else if (row == 4) {
            sv[0] = hv.tan[0]; sv[1] = hv.tan[1]; sv[2] = hv.tan[2]; sv[3] = 1.0f;
        } else {
            sv[0] = hv.tex[(row - 5) & 7][0];
            sv[1] = hv.tex[(row - 5) & 7][1];
            sv[2] = 1.0f;
            sv[3] = 1.0f;
        }
        if (form == 0 && row < 5) {
            sv[2] = 1.0f;
            sv[3] = 1.0f;
        }
        float t[3];
        if (type == 0) {
            const int tm = hv.mtx[miIdx[i]] & 63;
            const float* m = reinterpret_cast<const float*>(&g.xfMem[tm * 4]);
            t[0] = m[0] * sv[0] + m[1] * sv[1] + m[2] * sv[2] + m[3] * sv[3];
            t[1] = m[4] * sv[0] + m[5] * sv[1] + m[6] * sv[2] + m[7] * sv[3];
            t[2] = proj ? (m[8] * sv[0] + m[9] * sv[1] + m[10] * sv[2] + m[11] * sv[3]) : 1.0f;
            if (x.dualTex) {
                const uint32_t pt = x.postF[i] & 63;
                const bool norm = ((x.postF[i] >> 8) & 1) != 0;
                if (norm) {
                    const float len = len3(t);
                    if (len > 0.0f) {
                        t[0] /= len;
                        t[1] /= len;
                        t[2] /= len;
                    }
                }
                const uint32_t* pm2 = &g.xfMem[0x500 + pt * 4];
                float pv[4] = {t[0], t[1], t[2], 1.0f};
                float t2[3];
                mat3x4(pm2, pv, 1.0f, t2);
                t[0] = t2[0];
                t[1] = t2[1];
                t[2] = t2[2];
            }
        } else if (type == 1) {
            const int s2 = (embSrc < uint32_t(i)) ? int(embSrc) : 0;
            t[0] = tcs[s2][0];
            t[1] = tcs[s2][1];
            t[2] = tcs[s2][2];
        } else {
            const float* cc = type == 3 ? col1 : col0;
            t[0] = cc[0];
            t[1] = cc[1];
            t[2] = 1.0f;
        }
        tcs[i][0] = t[0];
        tcs[i][1] = t[1];
        tcs[i][2] = t[2];
    }
    // Projection (xe's VS formulas) into clip space; RSX does the viewport mapping.
    float clip[4];
    if (x.ortho) {
        // xe's ortho branch: clip = (p0.x*vx + p0.y, p0.z*vy + p0.w, p1.x*vz + p1.y, 1), with
        // u_proj[0] = proj[0..3] and u_proj[1].xy = proj[4..5] as float4 rows.
        clip[0] = x.proj[0] * vpos[0] + x.proj[1];
        clip[1] = x.proj[2] * vpos[1] + x.proj[3];
        clip[2] = x.proj[4] * vpos[2] + x.proj[5];
        clip[3] = 1.0f;
    } else {
        clip[0] = x.proj[0] * vpos[0] + x.proj[1] * vpos[2];
        clip[1] = x.proj[2] * vpos[1] + x.proj[3] * vpos[2];
        clip[2] = x.proj[4] * vpos[2] + x.proj[5];
        clip[3] = -vpos[2];
    }
    const float ndcZ = clip[3] != 0.0f ? clip[2] / clip[3] : 0.0f;
    const float zw01 = (x.vp[5] + x.vp[2] * ndcZ) / 16777215.0f;
    o[0] = clip[0];
    o[1] = clip[1];
    o[2] = clip[2];
    o[3] = clip[3];
    o[4] = col0[0];
    o[5] = col0[1];
    o[6] = col0[2];
    o[7] = col0[3];
    o[8] = col1[0];
    o[9] = col1[1];
    o[10] = col1[2];
    o[11] = col1[3];
    for (int i = 0; i < 8; i++) {
        float* t = o + 12 + i * 4;
        t[0] = tcs[i][0] * x.coordScale[i];
        t[1] = tcs[i][1] * coordScaleYc[i];
        t[2] = tcs[i][2];
        t[3] = 0.0f;
    }
    o[12 + 3] = zw01;    // tc0.w: depth 0..1 (xe's o.pos.z)
    o[16 + 3] = clip[3]; // tc1.w: clip w (xe's fz = tc0.w / tc1.w)
}

// ------------------------------------------------------------------ ring chunks
static bool initChunks() {
    if (s_chunksInit) return true;
    for (int i = 0; i < kChunks; i++) {
        const size_t vbytes = size_t(kChunkVerts) * kOutFloats * 4;
        const size_t ibytes = size_t(kChunkIdx) * 2;
        void* p = memalign(1024, vbytes + ibytes + 4096);
        if (!p) return false;
        s_chunks[i].verts = (float*)p;
        s_chunks[i].idx = (uint16_t*)((uint8_t*)p + vbytes);
        if (cellGcmAddressToOffset(s_chunks[i].verts, &s_chunks[i].vertsOff) != CELL_OK) return false;
        if (cellGcmAddressToOffset(s_chunks[i].idx, &s_chunks[i].idxOff) != CELL_OK) return false;
    }
    // Copy readback surface (main, pitch aligned): EFB copies land here at ow x oh.
    s_copySurfPitch = (EFB_W * 4 + 63) & ~63u;
    s_copySurf = (uint8_t*)memalign(1024, size_t(s_copySurfPitch) * EFB_H);
    if (!s_copySurf) return false;
    cellGcmAddressToOffset(s_copySurf, &s_copySurfOff);
    s_chunksInit = true;
    return true;
}

static Chunk* nextChunk() {
    Chunk& c = s_chunks[s_chunkNext];
    if (s_chunkNext == 0) gpuFinish();  // wrapping: the GPU may still read the oldest chunk
    s_chunkNext = (s_chunkNext + 1) & (kChunks - 1);
    return &c;
}

// ------------------------------------------------------------------ flushBatch
static void flushBatchImpl() {
    if (batchEmpty() || !deviceReady() || !initChunks()) {
        resetBatch();
        return;
    }
    if (!applyState()) {
        resetBatch();
        return;
    }
    const uint32_t gen = g.bp[BP_GENMODE];
    const uint32_t nstReal = ((gen >> 10) & 15) + 1;
    const uint32_t nind = (gen >> 16) & 7;
    int stages = int(nstReal);
    if (stages > 8) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            logmsg("[rsx] %u TEV stages: executing the first 8 (later stages dropped)", nstReal);
        }
        stages = 8;
    }
    const bool withInd = nind > 0 && stages <= 4;
    FpProg* prog = g_fpProgFor(stages, withInd);
    if (!prog) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            logmsg("[rsx] no FP variant for %d stages (ind %d): batch dropped", stages, withInd ? 1 : 0);
        }
        resetBatch();
        return;
    }
    // Bind textures: stage maps to stage units, indirect maps to the ind units.
    float texW[8] = {0}, texH[8] = {0};
    const RsxTex* stageTex[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    RsxTex* indTex[4] = {0, 0, 0, 0};
    uint32_t usedMaps = 0;
    for (uint32_t st = 0; st < nstReal && st < 16; st++) {
        const uint32_t ord = (g.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
        if ((ord >> 6) & 1) usedMaps |= 1u << (ord & 7);
    }
    for (uint32_t i = 0; i < nind && i < 4; i++) usedMaps |= 1u << ((g.bp[BP_RAS1_IREF] >> (6 * i)) & 7);
    for (int st = 0; st < stages; st++) {
        const uint32_t ord = (g.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
        const int map = int(ord & 7);
        stageTex[st] = rsxBindMap(map, prog->texUnit[st], &texW[map], &texH[map]);
    }
    if (withInd) {
        for (uint32_t i = 0; i < nind && i < 4; i++) {
            const int map = int((g.bp[BP_RAS1_IREF] >> (6 * i)) & 7);
            float iw = 0, ih = 0;
            indTex[i] = rsxBindMap(map, prog->indUnit[i], &iw, &ih);
            if (!texW[map]) {
                texW[map] = iw;
                texH[map] = ih;
            }
        }
    }
    (void)usedMaps;
    // Indirect per-stage tex sizes + uv scales into the pow2 canvases (folded into the consts by
    // buildFpConsts via indTex/stageTex; the tsz/indtc slots are patched after the generic build).
    buildFpConsts(*prog, texW, texH, stageTex);
    if (nind > 0 && !withInd) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            logmsg("[rsx] indirect texturing with %d stages: drawn without distortion (ind variants cover <=4 stages)", stages);
        }
    }
    if (withInd) {
        const int indAt = 14 + stages * 37;
        for (int st = 0; st < stages; st++) {
            const uint32_t ind = g.bp[BP_IND_CMD + st] & 0x1FFFFF;
            if (!ind) continue;
            const uint32_t bt = ind & 3;
            const uint32_t ssPair = (g.bp[BP_RAS1_SS0 + (bt < 2 ? 0 : 1)] >> ((bt & 1) * 8)) & 0xFF;
            const RsxTex* it = bt < 4 ? indTex[bt] : 0;
            const float usx = it && it->pow2w ? float(it->w) / float(it->pow2w) : 1.0f;
            const float usy = it && it->pow2h ? float(it->h) / float(it->pow2h) : 1.0f;
            float* otc = prog->constBase + (indAt + st * 6 + 3) * 4;
            otc[0] = (1.0f / float(1 << (ssPair & 15))) * usx;
            otc[1] = (1.0f / float(1 << ((ssPair >> 4) & 15))) * usy;
            const uint32_t ord = (g.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
            const int map = int(ord & 7);
            float* otsz = prog->constBase + (indAt + st * 6 + 4) * 4;
            otsz[0] = texW[map];
            otsz[1] = texH[map];
        }
    }
    uploadFpConsts(*prog);

    computeCoordScales(texW, texH);
    XfState xf;
    loadXfState(xf, texW, texH);

    // Programs + state that depends on the variant.
    cellGcmSetVertexProgram(g_vsProg, g_vsUcode);
    cellGcmSetFragmentProgram(prog->prog, prog->ucodeOffset);
    const float zt = zTextureDepth();
    if (zt >= 0.0f) {
        float scale[4] = {xf.vp[0], xf.vp[1], 0.0f, 0.0f};
        float offset[4] = {xf.vp[3] - 342.0f, xf.vp[4] - 342.0f, zt, 0.0f};
        cellGcmSetViewport(0, 0, EFB_W, EFB_H, 0.0f, 1.0f, scale, offset);
    }

    const uint32_t primType = s_bclass == PRIM_TRIS ? CELL_GCM_PRIMITIVE_TRIANGLES
                              : s_bclass == PRIM_LINES ? CELL_GCM_PRIMITIVE_LINES
                                                       : CELL_GCM_PRIMITIVE_POINTS;
    const uint32_t nverts = s_bcount;
    const uint32_t nidx = uint32_t(s_bidx.size());
    if (nidx == 0 || nverts == 0) {
        resetBatch();
        return;
    }
    // Transform into ring chunks (a batch larger than a chunk is drawn in vertex-range pieces;
    // indices crossing a piece boundary are dropped with a log — primitives stay far below this).
    if (nverts > kChunkVerts) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            logmsg("[rsx] batch of %u verts exceeds chunk %d: drawn in pieces", nverts, kChunkVerts);
        }
    }
    for (uint32_t baseV = 0; baseV < nverts; baseV += kChunkVerts) {
        const uint32_t pieceVerts = nverts - baseV > kChunkVerts ? kChunkVerts : nverts - baseV;
        Chunk* ch = nextChunk();
        const uint8_t* srcBase = &s_bdata[size_t(baseV) * s_bstride];
        for (uint32_t i = 0; i < pieceVerts; i++)
            transformVertex(xf, srcBase + size_t(i) * s_bstride, ch->verts + size_t(i) * kOutFloats);
        // Indices for this piece (rebased to the piece).
        uint32_t* pieceIdxCount = 0;
        (void)pieceIdxCount;
        static uint32_t s_pieceIdx[3 * kChunkVerts];
        uint32_t pc = 0;
        for (uint32_t i = 0; i < nidx; i++) {
            const uint32_t vi = s_bidx[i];
            if (vi >= baseV && vi < baseV + pieceVerts && pc < kChunkIdx) s_pieceIdx[pc++] = vi - baseV;
        }
        for (uint32_t i = 0; i < pc; i++) ch->idx[i] = uint16_t(s_pieceIdx[i]);
        if (s_bclass == PRIM_LINES && nidx > 0) {
            // Lines/points draw from the vertex array directly handled below via index array too.
        }
        // Vertex arrays: ATTR0 pos, ATTR1/2 colours, ATTR3..10 texcoords (interleaved 44 floats).
        const uint32_t stride = kOutFloats * 4;
        cellGcmSetVertexDataArray(0, 0, stride, 4, CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_MAIN, ch->vertsOff);
        cellGcmSetVertexDataArray(1, 0, stride, 4, CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_MAIN, ch->vertsOff + 16);
        cellGcmSetVertexDataArray(2, 0, stride, 4, CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_MAIN, ch->vertsOff + 32);
        for (int t = 0; t < 8; t++)
            cellGcmSetVertexDataArray(uint32_t(3 + t), 0, stride, 4, CELL_GCM_VERTEX_F, CELL_GCM_LOCATION_MAIN,
                                      ch->vertsOff + uint32_t((12 + t * 4) * 4));
        cellGcmSetDrawIndexArray(primType, pc, CELL_GCM_DRAW_INDEX_ARRAY_TYPE_16,
                                 CELL_GCM_LOCATION_MAIN, ch->idxOff);
        bumpEfbGen();
    }
    resetBatch();
}

// ------------------------------------------------------------------ EFB copies
static void copyEfbTexture(uint32_t ctrl) {
    if (!initChunks()) return;
    const uint32_t src = g.bp[BP_COPY_SRC_TL], size = g.bp[BP_COPY_SRC_WH];
    int x = int(src & 0x3FF), y = int((src >> 10) & 0x3FF);
    int w = int(size & 0x3FF) + 1, h = int((size >> 10) & 0x3FF) + 1;
    const void* dest = g.copyDest;
    if (x + w > EFB_W) w = EFB_W - x;
    if (y + h > EFB_H) h = EFB_H - y;
    if (w < 1 || h < 1) return;
    const uint32_t fmt = ((ctrl >> 3) & 1) << 3 | ((ctrl >> 4) & 7);
    const bool zcopy = (g.bp[BP_PE_CONTROL] & 7) == 3;
    const bool half = (ctrl >> 9) & 1;
    int ow = half ? w / 2 : w, oh = half ? h / 2 : h;
    if (ow < 1) ow = 1;
    if (oh < 1) oh = 1;
    const uint32_t layout = copyLayout(fmt, zcopy);
    // Blit the EFB rectangle into the main-memory readback surface at native size.
    const uint32_t pitch = (uint32_t(ow) * 4 + 63) & ~63u;
    setBlitSurface(s_copySurfOff, pitch, uint32_t(ow), uint32_t(oh), false);
    setViewportFull(uint32_t(ow), uint32_t(oh));
    blitEfbRect(x, y, w, h, zcopy, true);
    gpuFinish();
    setEfbSurface();
    // Compact rows and encode into guest RAM (the always-write-back v1 path; the Xbox back end
    // defers this — see the note in rsx_gx.h).
    static uint8_t* rgba = 0;
    static size_t rgbaCap = 0;
    const size_t need = size_t(ow) * oh * 4;
    if (need > rgbaCap) {
        free(rgba);
        rgba = (uint8_t*)malloc(need);
        rgbaCap = need;
    }
    if (!rgba) return;
    if (pitch == uint32_t(ow) * 4) {
        memcpy(rgba, s_copySurf, need);
    } else {
        for (int row = 0; row < oh; row++)
            memcpy(rgba + size_t(row) * ow * 4, s_copySurf + size_t(row) * pitch, size_t(ow) * 4);
    }
    if (half) {
        // The blit sampled the full rectangle into ow x oh with point sampling at texel centres:
        // a half copy takes every second texel — the nearest blit above already stepped by the
        // surface size, so texels are the even ones picked by centre alignment; nothing to redo.
    }
    if (zcopy && layout == 3) {
        // Depth IA8 (Z16): encode<3> stores (A, R) from the texel; the depth words are
        // (I = z>>8, A = z&255): with our packed RGB (r=z>>16, g=z>>8&255), set A := g here
        // (R already holds z>>16 = the Z16 intensity's top byte).
        for (size_t i = 0; i < size_t(ow) * oh; i++) rgba[i * 4 + 3] = rgba[i * 4 + 1];
    }
    encodeTexture(rgba, layout, uint32_t(ow), uint32_t(oh), (uint8_t*)dest);
    rsxRegisterCopy(dest, rgba, ow, oh, layout);
    bumpEfbGen();
}

}  // namespace

}  // namespace rsx

// ------------------------------------------------------------------ batch contract (gx_internal.h)
using namespace rsx;  // flushBatchImpl and friends (the anonymous-namespace helpers above)
void onStateChange() {
    if (!batchEmpty()) flushBatchImpl();
}

PrimClass primClass(uint8_t op) { return op >= 0xB8 ? PRIM_POINTS : op >= 0xA8 ? PRIM_LINES : PRIM_TRIS; }

uint8_t* primitiveBegin(uint8_t op, uint32_t n, uint32_t fmt, uint32_t stride) {
    const PrimClass cls = primClass(op);
    if (!batchEmpty() && (cls != s_bclass || fmt != s_bfmt || s_bcount + n > kMaxBatchVerts)) flushBatchImpl();
    s_bclass = cls;
    s_bfmt = fmt;
    s_bstride = stride;
    s_bdata.resize(size_t(s_bcount + n) * stride);
    return &s_bdata[size_t(s_bcount) * stride];
}

uint32_t primitiveIndices(uint8_t op, uint32_t n, uint32_t base, uint32_t* w) {
    uint32_t* const w0 = w;
    switch (op & 0xF8) {
    case 0x80:
    case 0x88:  // quads
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            *w++ = base + i;
            *w++ = base + i + 1;
            *w++ = base + i + 2;
            *w++ = base + i;
            *w++ = base + i + 2;
            *w++ = base + i + 3;
        }
        break;
    case 0x90:
        for (uint32_t i = 0; i + 2 < n; i += 3) {
            *w++ = base + i;
            *w++ = base + i + 1;
            *w++ = base + i + 2;
        }
        break;
    case 0x98:
        for (uint32_t i = 2; i < n; i++) {
            if (i & 1) {
                *w++ = base + i - 1;
                *w++ = base + i - 2;
            } else {
                *w++ = base + i - 2;
                *w++ = base + i - 1;
            }
            *w++ = base + i;
        }
        break;
    case 0xA0:
        for (uint32_t i = 2; i < n; i++) {
            *w++ = base;
            *w++ = base + i - 1;
            *w++ = base + i;
        }
        break;
    case 0xA8:
        for (uint32_t i = 0; i + 1 < n; i += 2) {
            *w++ = base + i;
            *w++ = base + i + 1;
        }
        break;
    case 0xB0:
        for (uint32_t i = 1; i < n; i++) {
            *w++ = base + i - 1;
            *w++ = base + i;
        }
        break;
    default:
        for (uint32_t i = 0; i < n; i++) *w++ = base + i;
        break;
    }
    return uint32_t(w - w0);
}

void primitiveEnd(uint8_t op, uint32_t n) {
    if (!deviceReady() || n == 0) return;
    const uint32_t base = s_bcount;
    s_bcount += n;
    static std::vector<uint32_t> tmpIdx;
    tmpIdx.resize(size_t(n) * 3);
    const uint32_t k = primitiveIndices(op, n, base, tmpIdx.empty() ? (uint32_t*)0 : &tmpIdx[0]);
    const size_t at = s_bidx.size();
    s_bidx.resize(at + k);
    for (uint32_t i = 0; i < k; i++) s_bidx[at + i] = uint16_t(tmpIdx[i]);
}

void appendDecoded(PrimClass cls, uint32_t fmt, uint32_t stride, const uint8_t* verts, uint32_t n, const uint32_t* idx,
                   uint32_t nidx) {
    if (!batchEmpty() && (cls != s_bclass || fmt != s_bfmt || s_bcount + n > kMaxBatchVerts)) flushBatchImpl();
    s_bclass = cls;
    s_bfmt = fmt;
    s_bstride = stride;
    if (!deviceReady() || n == 0 || n > kMaxBatchVerts) return;
    const uint32_t base = s_bcount;
    s_bdata.resize(size_t(base + n) * stride);
    memcpy(&s_bdata[size_t(base) * stride], verts, size_t(n) * stride);
    s_bcount += n;
    const size_t at = s_bidx.size();
    s_bidx.resize(at + nidx);
    for (uint32_t i = 0; i < nidx; i++) s_bidx[at + i] = uint16_t(idx[i] + base);
}

void markXfMemDirty(uint32_t) {}  // the CPU transform reads xfMem at flush time

void flushBatch() { flushBatchImpl(); }

// ------------------------------------------------------------------ copies / peeks
void executeCopy(uint32_t ctrl) {
    if (!deviceReady()) {
        if ((ctrl >> 14) & 1) g_displayFrames++;
        return;
    }
    flushBatchImpl();
    const uint32_t src = g.bp[BP_COPY_SRC_TL], size = g.bp[BP_COPY_SRC_WH];
    int x = int(src & 0x3FF), y = int((src >> 10) & 0x3FF);
    int w = int(size & 0x3FF) + 1, h = int((size >> 10) & 0x3FF) + 1;
    const bool disp = (ctrl >> 14) & 1;
    const bool clear = (ctrl >> 11) & 1;
    if (x + w > EFB_W) w = EFB_W - x;
    if (y + h > EFB_H) h = EFB_H - y;
    if (w < 1 || h < 1) {
        if (disp) g_displayFrames++;
        return;
    }
    if (disp) {
        rsx::presentEfb(x, y, w, h);
        if (clear) rsx::clearRect(x, y, w, h);
        g_displayFrames++;
        return;
    }
    rsx::copyEfbTexture(ctrl);
    if (clear) rsx::clearRect(x, y, w, h);
}

uint32_t peekColor(int x, int y) { return rsx::peekColorImpl(x, y); }
uint32_t peekZ(int x, int y) { return rsx::peekZImpl(x, y); }

}  // namespace gx

// lm_gx_init lives in Source/gx/lm_gx_glue.cpp (shared with the Xbox 360 build): it calls
// gx::GXPC_SetMemBase and GXPC_InitAuto, both provided by rsx_gx_render.cpp.
