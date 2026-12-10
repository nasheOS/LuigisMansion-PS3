// RSX back end of sms_gx for the PS3 (Cell SDK 475): the renderer side of
// platform/gx/src/gx_internal.h on the RSX (libgcm), the counterpart of the Xbox 360's
// xenon/gx back end (xe_gx_*). The GX core (gx_api.cpp, gx_fifo.cpp) turns every GX call,
// display list and pipe write into register writes and decoded vertex batches; this draws them.
//
//   rsx_gx_vertices.cpp  the batch: XF transform on the PPU, pipeline state, draws
//   rsx_gx_tex.cpp       GX textures decoded into RSX textures, sampler state, EFB copies
//   rsx_gx_render.cpp    device/EFB/display surfaces, shader programs, present, copies, peeks
//
// RSX has no runtime shader compiler, so the TEV/XF shader work is an uber-shader compiled
// offline with sce-cgc (shaders/lm_fp.cg, one variant per stage count) with every GX choice
// passed as uniforms; the vertex shader is a pass-through because the XF transform (matrices,
// lighting, texgen, projection) runs on the PPU here.
#ifndef RSX_GX_H
#define RSX_GX_H

#include <cell/gcm.h>
#include <Cg/cg.h>
#include <stdint.h>
#include <string.h>
#include <vector>

namespace gx {
namespace rsx {

enum { EFB_W = 640, EFB_H = 528 };

// ------------------------------------------------------------------ device / surfaces
extern uint32_t s_localBase;       // CPU-visible base of RSX local memory (config.localAddress)
extern uint32_t s_localOffset;     // bump-allocator cursor (GCM offset)
extern uint32_t s_localTexBase;    // offset where texture allocations start (after fixed surfaces)
// Allocate `size` bytes (4 KiB aligned up to `align`) in RSX local memory; returns the GCM offset
// and the CPU-visible pointer. On exhaustion the texture cache is dropped (see rsx_gx_tex.cpp).
uint32_t allocLocal(uint32_t size, uint32_t align, void** cpuPtr);
// Reset the texture bump cursor (after a cellGcmFinish drain). Fixed surfaces live below the base.
void localResetTextures();

extern uint32_t g_efbColorOffset, g_efbDepthOffset, g_efbColorPitch, g_efbDepthPitch;
extern uint32_t g_dispW, g_dispH;
extern uint32_t g_dispColorOffset[2], g_dispPitch;
extern int g_dispIndex;  // display buffer currently being rendered to (flipped at each present)

// The EFB as the current render target (after a flip or a copy pass changed the surface).
void setEfbSurface();
// Set `surface` (colour only, pitch format) as the target with the given size, for blits.
void setBlitSurface(uint32_t colorOffset, uint32_t pitch, uint32_t w, uint32_t h, bool withDepth);
// Blit the EFB rectangle (x,y,w,h in EFB pixels, top-left origin) into the current target surface
// of size (tw,th) at clip rect (cx0,cy0,cx1,cy1 in NDC-ish clip coords of the target viewport
// already set by the caller): uses blit_vs/blit_fp. depthSrc: sample the EFB depth instead.
void blitEfbRect(int x, int y, int w, int h, bool depthSrc, bool nearest);
// Present the EFB region (x,y,w,h) to the display and flip (GXCopyDisp with the disp bit).
void presentEfb(int x, int y, int w, int h);
// Wait for the GPU to be completely done (readbacks, reuses).
void gpuFinish();

// ------------------------------------------------------------------ shaders
struct FpProg {
    CGprogram prog;            // embedded .fpo (sce_fp_rsx)
    void* ucodeLocal;          // copy of the ucode in local memory (fragment consts live after it)
    uint32_t ucodeOffset;      // GCM offset of that copy (the fragment-program const base)
    uint32_t ucodeSize;
    int numStages;
    bool withInd;
    // Named-parameter handles (filled at load; 0 when the compiled variant optimized it out).
    CGparameter pTevreg, pFog, pFogColor, pFogSel, pAlphaRef, pAcmp, pAop;
    CGparameter pKonst, pCm, pAm, pTc, pChan, pSw, pS0, pS1, pCmp, pDest, pUvs, pWrp;
    CGparameter pIn0, pIn1, pIn2, pIndTc, pTsz, pIndb, pIndMtx;
    int texUnit[16];           // RSX texture unit of u_tex0..15 (-1: absent)
    int indUnit[4];            // RSX texture unit of u_itex0..3
    CGparameter elem[512];     // packed-layout element handles (by vec4 index in the packed block)
    std::vector<float> shadow; // last uploaded const values (all uniforms, packed order below)
    float* constBase;          // packed values being uploaded this draw (shadow compare source)
    int constCount;            // vec4 count of the packed block
};
// The packed const block layout (flat float array, vec4 units), shared with uploadConstants():
//   tevreg[4], fog[1], fogcolor[1], fogsel[2], alpharef[1], acmp[4], aop[1]      (14)
//   konst[stages], cm[stages*16], am[stages*8], tc[stages*2], chan[stages*2], sw[stages],
//   s0[stages], s1[stages], cmp[stages], dest[stages*2], uvs[stages], wrp[stages]  (stages*37)
//   (ind only) in0,in1,in2,indtc,tsz,indb [stages each], indmtx[6]                 (stages*6 + 6)
enum { kFpConstFixed = 14 };
inline int fpConstCount(int stages, bool withInd) {
    return kFpConstFixed + stages * 37 + (withInd ? stages * 6 + 6 : 0);
}

extern CGprogram g_vsProg;          // lm_vs (pass-through)
extern void* g_vsUcode;
extern CGprogram g_blitVs, g_blitFp, g_clearFp, g_depthFp;
extern void* g_blitVsUcode;
extern uint32_t g_blitFpOffset, g_clearFpOffset, g_depthFpOffset;  // local ucode copies (const bases)
extern FpProg g_fpProgs[16];        // variants: [numStages-1] plain, indexed by stage count in code
extern FpProg* g_fpProgFor(int numStages, bool withInd);

// Upload a vec4 uniform by name to a fragment program at its const base (one FIFO transfer).
void setFpConst(FpProg& p, CGparameter param, const float* v4);
// Upload a packed const block (changed vec4s only) and update the program's const base.
void uploadFpConsts(FpProg& p);

// Device/lifecycle shared with the vertices file.
bool initDevice();
bool deviceReady();
void noteWidescreen();
uint32_t efbGeneration();
void bumpEfbGen();
void clearRect(int x, int y, int w, int h);
void setViewportFull(uint32_t w, uint32_t h);
uint32_t peekColorImpl(int x, int y);
uint32_t peekZImpl(int x, int y);

// ------------------------------------------------------------------ textures (rsx_gx_tex.cpp)
struct RsxTex {
    uint32_t offset;      // GCM offset in local memory (swizzled, pow2 canvas)
    int w, h;             // the GX texture's real size
    int pow2w, pow2h;     // the RSX canvas size
    uint32_t size;        // local bytes used
    RsxTex() : offset(0), w(0), h(0), pow2w(0), pow2h(0), size(0) {}
};

void rsxTexInit();
// Bind map's GX texture (decode/upload on first use), set its sampler state on `unit` from the
// BP texture-mode registers of the map, and report the GX size in outW/outH. Returns the upload
// (white 1x1 when the map has no image). The returned texture's pow2 canvas is what the shader's
// u_uvs scale accounts for.
RsxTex* rsxBindMap(int map, int unit, float* outW, float* outH);
// The 1x1 white texture.
RsxTex* rsxWhiteTex();
// Register an EFB copy's texture (uploaded from its read-back RGBA rows, top first, w*h).
// `dest` is the guest-RAM destination the copy wrote (the map image pointer a later bind sees).
void rsxRegisterCopy(const void* dest, const uint8_t* rgba, int w, int h, uint32_t layout);
bool rsxIsCopyTex(const void* addr);
void rsxTexInvalidateAll();
void rsxTexInvalidateRange(const void* p, uint32_t n);

// GX sampler state of a map (for the uber-shader's wrap uniforms and the RSX texture state).
struct SamplerState {
    int wrapS, wrapT;     // GX wrap (BP_TX_MODE bits): 0 clamp, 1 repeat, 2 mirror, 3 repeat
    bool magLinear;
    int minKind;          // 0 point, 1 linear (GX mip bits, without mipmaps in v1)
    float lodBias;
};
SamplerState rsxSamplerState(int map);

// ------------------------------------------------------------------ shared helpers
int nextPow2(int v);
void texFailLog(const char* fmt, ...);

}  // namespace rsx
}  // namespace gx

#endif
