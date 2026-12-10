// RSX textures: GX textures decoded (gx::decodeTexture, xe_gx_codec.cpp) into an edge-extended
// pow2 RGBA canvas in main memory and converted to RSX swizzled layout in local memory with
// cellGcmSetConvertSwizzleFormat. Only level 0 is uploaded (v1: mipmapped GX textures sample
// without mips; see the stage sampler state below). EFB copies register their read-back RGBA
// here (rsxRegisterCopy) and serve exact-layout binds, as the Xbox back end's copy textures do.
#include "rsx_gx.h"
#include "../runtime/log.h"
#include "gx_internal.h"
#include <map>
#include <stdlib.h>
#include <string.h>

using namespace cell::Gcm;  // the implicit-context C++ cellGcm* functions, as in the SDK samples

namespace gx {
namespace rsx {

int nextPow2(int v) {
    int p = 1;
    while (p < v) p <<= 1;
    return p < 4 ? 4 : p;
}

// ------------------------------------------------------------------ cache
struct TexKey {
    const void* ptr;
    uint32_t fmt, w, h, tlutName, tlutFmt;
    bool operator<(const TexKey& o) const {
        if (ptr != o.ptr) return ptr < o.ptr;
        if (fmt != o.fmt) return fmt < o.fmt;
        if (w != o.w) return w < o.w;
        if (h != o.h) return h < o.h;
        if (tlutName != o.tlutName) return tlutName < o.tlutName;
        return tlutFmt < o.tlutFmt;
    }
    bool operator==(const TexKey& o) const {
        return ptr == o.ptr && fmt == o.fmt && w == o.w && h == o.h && tlutName == o.tlutName && tlutFmt == o.tlutFmt;
    }
};

struct TexEntry {
    RsxTex tex;
    uint64_t dataHash, tlutHash;
    uint32_t checkedClock;
    uint32_t checkedFrame;
    uint32_t bytes;  // RAM span of level 0 (+ tlut span handled at check time)
    bool hashAlways;
    TexEntry() : dataHash(0), tlutHash(0), checkedClock(0), checkedFrame(0), bytes(0), hashAlways(false) {}
};

static std::map<TexKey, TexEntry> s_cache;
static uint32_t s_gen = 1;

// EFB-copy registry: guest destination -> uploaded copy texture + its GX layout/size.
struct CopyEntry {
    RsxTex tex;
    uint32_t layout, gw, gh, span;
    CopyEntry() : layout(0xFFFFFFFFu), gw(0), gh(0), span(0) {}
};
static std::map<const void*, CopyEntry> s_copies;

static RsxTex s_white;
static bool s_whiteReady = false;

static uint32_t tlutSpan(uint32_t fmt) { return fmt == 8 ? 32 : fmt == 9 ? 512 : fmt == 10 ? 0x8000 : 0; }

// Edge-extend the decoded w*h RGBA image into a pow2w*pow2h canvas (malloc'ed, caller frees):
// rows replicated right, then bottom rows replicated down. GX CLAMP then reads the real edge.
static uint8_t* makeCanvas(const uint8_t* rgba, int w, int h, int pow2w, int pow2h) {
    uint8_t* c = (uint8_t*)malloc(size_t(pow2w) * pow2h * 4);
    if (!c) return 0;
    for (int y = 0; y < pow2h; y++) {
        const uint8_t* srcRow = rgba + size_t(y < h ? y : h - 1) * w * 4;
        uint8_t* dstRow = c + size_t(y) * pow2w * 4;
        memcpy(dstRow, srcRow, size_t(w) * 4);
        for (int x = w; x < pow2w; x++) memcpy(dstRow + size_t(x) * 4, srcRow + size_t(w - 1) * 4, 4);
    }
    return c;
}

// Upload an edge-extended pow2 RGBA canvas (main memory) to a swizzled RSX local texture.
static bool uploadSwizzled(const uint8_t* canvas, int pow2w, int pow2h, RsxTex& out) {
    const uint32_t size = uint32_t(size_t(pow2w) * pow2h * 4);
    void* cpuPtr = 0;
    const uint32_t dstOff = allocLocal(size, 256, &cpuPtr);
    if (!dstOff || !cpuPtr) return false;
    uint32_t srcOff = 0;
    if (cellGcmAddressToOffset((void*)canvas, &srcOff) != CELL_OK) return false;
    cellGcmSetConvertSwizzleFormat(dstOff, uint32_t(pow2w), uint32_t(pow2h), 0, 0,
                                   srcOff, uint32_t(pow2w * 4), 0, 0,
                                   uint32_t(pow2w), uint32_t(pow2h), 4,
                                   CELL_GCM_TRANSFER_MAIN_TO_LOCAL);
    out.offset = dstOff;
    out.pow2w = pow2w;
    out.pow2h = pow2h;
    out.size = size;
    return true;
}

static void bindTextureUnit(int unit, const RsxTex& tex, const SamplerState& ss) {
    CellGcmTexture t;
    memset(&t, 0, sizeof(t));
    t.format = CELL_GCM_TEXTURE_A8R8G8B8 | CELL_GCM_TEXTURE_SZ | CELL_GCM_TEXTURE_NR;
    t.mipmap = 1;
    t.dimension = CELL_GCM_TEXTURE_DIMENSION_2;
    t.cubemap = CELL_GCM_FALSE;
    t.remap = CELL_GCM_REMAP_MODE(CELL_GCM_TEXTURE_REMAP_ORDER_XYXY,
                                  CELL_GCM_TEXTURE_REMAP_FROM_A, CELL_GCM_TEXTURE_REMAP_FROM_R,
                                  CELL_GCM_TEXTURE_REMAP_FROM_G, CELL_GCM_TEXTURE_REMAP_FROM_B,
                                  CELL_GCM_TEXTURE_REMAP_REMAP, CELL_GCM_TEXTURE_REMAP_REMAP,
                                  CELL_GCM_TEXTURE_REMAP_REMAP, CELL_GCM_TEXTURE_REMAP_REMAP);
    t.width = uint32_t(tex.pow2w);
    t.height = uint32_t(tex.pow2h);
    t.depth = 1;
    t.pitch = 0;
    t.location = CELL_GCM_LOCATION_LOCAL;
    t.offset = tex.offset;
    cellGcmSetTexture(uint32_t(unit), &t);
    cellGcmSetTextureControl(uint32_t(unit), CELL_GCM_TRUE, 0, 0, CELL_GCM_TEXTURE_MAX_ANISO_1);
    // The uber-shader does GX wrap (repeat/mirror in real uv, clamp via the canvas), so every
    // stage sampler clamps at the pow2 canvas edge.
    cellGcmSetTextureAddress(uint32_t(unit),
                             CELL_GCM_TEXTURE_CLAMP_TO_EDGE, CELL_GCM_TEXTURE_CLAMP_TO_EDGE,
                             CELL_GCM_TEXTURE_CLAMP_TO_EDGE,
                             CELL_GCM_TEXTURE_UNSIGNED_REMAP_NORMAL,
                             CELL_GCM_TEXTURE_ZFUNC_LESS, 0);
    cellGcmSetTextureFilter(uint32_t(unit), 0,
                            ss.minKind ? CELL_GCM_TEXTURE_LINEAR : CELL_GCM_TEXTURE_NEAREST,
                            ss.magLinear ? CELL_GCM_TEXTURE_LINEAR : CELL_GCM_TEXTURE_NEAREST,
                            CELL_GCM_TEXTURE_CONVOLUTION_QUINCUNX);
}

SamplerState rsxSamplerState(int map) {
    const uint32_t mode0 = g.bp[bpTexReg(BP_TX_MODE0, map)];
    SamplerState ss;
    ss.wrapS = int(mode0 & 3);
    ss.wrapT = int((mode0 >> 2) & 3);
    ss.magLinear = ((mode0 >> 4) & 1) != 0;
    const uint32_t mf = (mode0 >> 5) & 7;
    ss.minKind = (mf & 4) ? 1 : 0;  // GX mip bits: linear min filter (no mips uploaded in v1)
    ss.lodBias = float(int8_t((mode0 >> 9) & 0xFF)) / 32.0f;
    return ss;
}

RsxTex* rsxWhiteTex() {
    if (!s_whiteReady) {
        const uint8_t px[4] = {255, 255, 255, 255};
        uint8_t* canvas = makeCanvas(px, 1, 1, 4, 4);
        if (canvas) {
            s_white.w = s_white.h = 1;
            if (uploadSwizzled(canvas, 4, 4, s_white)) s_whiteReady = true;
            free(canvas);
        }
        if (!s_whiteReady) {
            // Last resort: a zero offset (binds whatever is at local 0); logged by the caller paths.
            s_white.offset = 0;
            s_white.pow2w = s_white.pow2h = 4;
            s_whiteReady = true;
        }
    }
    return &s_white;
}

RsxTex* rsxBindMap(int map, int unit, float* outW, float* outH) {
    const uint32_t mode0 = g.bp[bpTexReg(BP_TX_MODE0, map)];
    const uint32_t mode1 = g.bp[bpTexReg(BP_TX_MODE1, map)];
    const uint32_t img0 = g.bp[bpTexReg(BP_TX_IMAGE0, map)];
    const uint32_t tlutReg = g.bp[bpTexReg(BP_TX_TLUT, map)];
    const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
    const uint8_t* ptr = g.texImage[map];
    *outW = float(w);
    *outH = float(h);
    const SamplerState ss = rsxSamplerState(map);
    (void)mode1;

    if (!ptr) {
        bindTextureUnit(unit, *rsxWhiteTex(), ss);
        return rsxWhiteTex();
    }

    // EFB copy? An exact layout/size read of a copy the back end wrote back serves its texture.
    std::map<const void*, CopyEntry>::iterator ct = s_copies.find(ptr);
    if (ct != s_copies.end() && ct->second.tex.offset && fmt == ct->second.layout && w == ct->second.gw &&
        h == ct->second.gh) {
        bindTextureUnit(unit, ct->second.tex, ss);
        return &ct->second.tex;
    }

    const bool ci = fmt == 8 || fmt == 9 || fmt == 10;
    TexKey key;
    key.ptr = ptr;
    key.fmt = fmt;
    key.w = w;
    key.h = h;
    key.tlutName = ci ? (tlutReg & 0x3FF) : 0;
    key.tlutFmt = ci ? ((tlutReg >> 10) & 3) : 0;
    const uint8_t* tlut = ci ? g.tlutMem + ((tlutReg & 0x3FF) << 9) : (const uint8_t*)0;
    uint32_t tlutBytes = tlutSpan(fmt);
    if (tlut && ((tlutReg & 0x3FF) << 9) + tlutBytes > TMEM_TLUT_SIZE)
        tlutBytes = TMEM_TLUT_SIZE - ((tlutReg & 0x3FF) << 9);

    TexEntry& e = s_cache[key];
    const uint32_t total = texLevelBytes(fmt, w, h);
    bool upload = e.tex.offset == 0;
    if (!upload) {
        const uint32_t now = g_displayFrames;
        const bool fresh = trustWriteStamps() && !e.hashAlways && unwrittenSince(ptr, total, e.checkedClock) &&
                           now - e.checkedFrame < kRecheckFrames &&
                           (tlut ? hashBytes(tlut, tlutBytes) : 0) == e.tlutHash;
        if (!fresh) {
            const uint64_t dh = hashBytes(ptr, total);
            const uint64_t th = tlut ? hashBytes(tlut, tlutBytes) : 0;
            if (dh != e.dataHash || th != e.tlutHash) {
                upload = true;
                if (trustWriteStamps() && !e.hashAlways && unwrittenSince(ptr, total, e.checkedClock))
                    e.hashAlways = true;  // changed with no stamp: always hash from now on
            }
            e.dataHash = dh;
            e.tlutHash = th;
            e.checkedClock = writeClock();
            e.checkedFrame = now;
            e.bytes = total;
        }
    }
    if (upload) {
        const int pow2w = nextPow2((int)w), pow2h = nextPow2((int)h);
        uint8_t* rgba = (uint8_t*)malloc(size_t(w) * h * 4);
        if (rgba) decodeTexture(ptr, fmt, w, h, tlut, key.tlutFmt, rgba);
        uint8_t* canvas = rgba ? makeCanvas(rgba, (int)w, (int)h, pow2w, pow2h) : 0;
        RsxTex tex;
        tex.w = (int)w;
        tex.h = (int)h;
        bool ok = canvas && uploadSwizzled(canvas, pow2w, pow2h, tex);
        free(rgba);
        free(canvas);
        if (!ok) {
            lm_log("[tex] upload %ux%u fmt %u failed (white)", w, h, fmt);
            bindTextureUnit(unit, *rsxWhiteTex(), ss);
            return rsxWhiteTex();
        }
        e.tex = tex;
        e.dataHash = hashBytes(ptr, total);
        e.tlutHash = tlut ? hashBytes(tlut, tlutBytes) : 0;
        e.checkedClock = writeClock();
        e.checkedFrame = g_displayFrames;
        e.bytes = total;
        e.hashAlways = false;
    }
    bindTextureUnit(unit, e.tex, ss);
    return &e.tex;
}

void rsxRegisterCopy(const void* dest, const uint8_t* rgba, int w, int h, uint32_t layout) {
    const int pow2w = nextPow2(w), pow2h = nextPow2(h);
    uint8_t* canvas = makeCanvas(rgba, w, h, pow2w, pow2h);
    if (!canvas) return;
    RsxTex tex;
    tex.w = w;
    tex.h = h;
    const bool ok = uploadSwizzled(canvas, pow2w, pow2h, tex);
    free(canvas);
    if (!ok) return;
    CopyEntry& c = s_copies[dest];
    c.tex = tex;
    c.layout = layout;
    c.gw = uint32_t(w);
    c.gh = uint32_t(h);
    c.span = texLevelBytes(layout, uint32_t(w), uint32_t(h));
}

bool rsxIsCopyTex(const void* addr) { return s_copies.find(addr) != s_copies.end(); }

void rsxTexInvalidateAll() {
    s_gen++;
    s_cache.clear();
    s_copies.clear();
    // The caller (textureInvalidateAll in the render back end) drains the GPU before this when
    // local memory is reused; resetting the bump cursor here is safe only after that drain.
    localResetTextures();
}

void rsxTexInvalidateRange(const void* p, uint32_t n) {
    const uint8_t* lo = (const uint8_t*)p;
    const uint8_t* hi = lo + n;
    for (std::map<TexKey, TexEntry>::iterator it = s_cache.begin(); it != s_cache.end();) {
        const uint8_t* a = (const uint8_t*)it->first.ptr;
        if (a < hi && a + it->second.bytes > lo)
            it = s_cache.erase(it);
        else
            ++it;
    }
    for (std::map<const void*, CopyEntry>::iterator it = s_copies.begin(); it != s_copies.end();) {
        const uint8_t* a = (const uint8_t*)it->first;
        if (a < hi && a + it->second.span > lo)
            it = s_copies.erase(it);
        else
            ++it;
    }
}

void rsxTexInit() {
    s_cache.clear();
    s_copies.clear();
    s_whiteReady = false;
    s_gen = 1;
}

}  // namespace rsx
}  // namespace gx
