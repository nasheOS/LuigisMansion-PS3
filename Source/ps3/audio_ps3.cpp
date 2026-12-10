// Audio output on the PS3: one cellAudio port, the counterpart of Source/xbox360/audio360.cpp
// (XAudio2 there). The game side (Source/hle/hle_audio.cpp) pushes every AI block into the same
// FIFO; a host thread here takes blocks at the port's fixed 48 kHz, resampling the game's rate
// (32 kHz) by linear interpolation, and writes them into the port's shared-memory blocks
// (the fast-feed pattern of the SDK's playaudio sample): each block is planar [L 256][R 256] floats.
#include "../runtime/log.h"
#include "lm_ps3_platform.h"
#include <cell/audio.h>
#include <cell/sysmodule.h>
#include <string.h>
#include <sys/ppu_thread.h>
#include <sys/timer.h>

namespace {

const unsigned kFifo = 16384;  // frames at the game rate (0.5 s at 32 kHz), power of two
const int kPortBlocks = 8;     // cellAudio port blocks (256 samples each at 48 kHz)
const int kBlockSamples = CELL_AUDIO_BLOCK_SAMPLES;  // 256

short g_fifo[kFifo * 2];
volatile unsigned g_rd = 0, g_wr = 0;  // frame counters (single producer: the game; single consumer: this thread)
volatile unsigned g_underruns = 0;
uint32_t g_port = 0;
bool g_open = false;
int g_rate = 48000;
float* g_portAddr = 0;             // shared port memory: kPortBlocks x [L,R] x 256 floats
volatile uint64_t* g_readIndex = 0;  // block the hardware is reading now

void fill_block(float* dst) {
    // One 48 kHz block (256 frames) from the FIFO at g_rate, linear interpolation.
    static double phase = 0.0;  // in game frames, fractional position of the next output sample
    const double step = double(g_rate) / 48000.0;
    unsigned rd = g_rd;
    const unsigned avail = g_wr - rd;
    const int need = (int)(step * kBlockSamples) + 2;
    if ((int)avail < need && phase >= double(avail)) {
        g_underruns++;
    }
    float* L = dst;
    float* R = dst + kBlockSamples;
    for (int i = 0; i < kBlockSamples; i++) {
        const unsigned pos = rd + (unsigned)phase;
        const double fracPart = phase - (double)(unsigned)phase;  // in [0, 1)
        short l0 = 0, r0 = 0, l1 = 0, r1 = 0;
        if (pos - rd < avail) {
            const unsigned k = (pos & (kFifo - 1)) * 2;
            l0 = g_fifo[k];
            r0 = g_fifo[k + 1];
        }
        if (pos + 1 - rd < avail) {
            const unsigned k = ((pos + 1) & (kFifo - 1)) * 2;
            l1 = g_fifo[k];
            r1 = g_fifo[k + 1];
        }
        const float f = (float)fracPart;
        L[i] = (l0 + (l1 - l0) * f) * (1.0f / 32768.0f);
        R[i] = (r0 + (r1 - r0) * f) * (1.0f / 32768.0f);
        phase += step;
    }
    // Advance the read counter past what was consumed, in whole frames.
    const unsigned whole = (unsigned)phase;
    phase -= whole;
    __sync_synchronize();
    g_rd = rd + whole;
}

void audio_thread(uint64_t) {
    uint64_t last = 0;
    unsigned nextWrite = 0;
    bool primed = false;
    for (;;) {
        const uint64_t cur = *g_readIndex;
        if (cur == last && primed) {
            sys_timer_usleep(500);
            continue;
        }
        last = cur;
        // Fill every block the hardware has passed since last time (normally one).
        do {
            if (g_open) {
                fill_block(g_portAddr + nextWrite * kBlockSamples * 2);
                __sync_synchronize();
            }
            nextWrite = (nextWrite + 1) % kPortBlocks;
            primed = true;
        } while (nextWrite != (unsigned)((cur + 1) % kPortBlocks));
    }
}

}  // namespace

bool lm_audio_open(int rate) {
    if (g_open) return true;
    g_rate = rate > 0 ? rate : 48000;
    int r = cellSysmoduleLoadModule(CELL_SYSMODULE_AUDIO);
    if (r != CELL_OK) {
        lm_log("[audio] cellSysmoduleLoadModule(AUDIO) failed: %08X (no sound)", (unsigned)r);
        return false;
    }
    r = cellAudioInit();
    if (r != CELL_OK) {
        lm_log("[audio] cellAudioInit failed: %08X (no sound)", (unsigned)r);
        return false;
    }
    CellAudioPortParam param;
    memset(&param, 0, sizeof(param));
    param.nChannel = 2;
    param.nBlock = kPortBlocks;
    param.attr = CELL_AUDIO_PORTATTR_OUT_STREAM1;
    param.level = 1.0f;
    r = cellAudioPortOpen(&param, &g_port);
    if (r != CELL_OK) {
        lm_log("[audio] cellAudioPortOpen failed: %08X (no sound)", (unsigned)r);
        return false;
    }
    CellAudioPortConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    r = cellAudioGetPortConfig(g_port, &cfg);
    if (r != CELL_OK) {
        lm_log("[audio] cellAudioGetPortConfig failed: %08X (no sound)", (unsigned)r);
        return false;
    }
    g_portAddr = (float*)(uintptr_t)cfg.portAddr;
    g_readIndex = (volatile uint64_t*)(uintptr_t)cfg.readIndexAddr;
    for (int i = 0; i < kPortBlocks * kBlockSamples * 2; i++) g_portAddr[i] = 0.0f;
    g_open = true;
    sys_ppu_thread_t tid = 0;
    sys_ppu_thread_create(&tid, audio_thread, 0, 780, 64 * 1024, 0, "lm_audio");
    r = cellAudioPortStart(g_port);
    if (r != CELL_OK) {
        lm_log("[audio] cellAudioPortStart failed: %08X (no sound)", (unsigned)r);
        return false;
    }
    lm_log("[audio] cellAudio output: %d Hz game rate -> 48 kHz port, %d blocks of %d", g_rate, kPortBlocks, kBlockSamples);
    return true;
}

// frames: AI order (R, L) 16-bit pairs; stored as (L, R). Drops what does not fit.
void lm_audio_push(const short* ai, unsigned frames) {
    if (!g_open) return;
    unsigned wr = g_wr;
    const unsigned room = kFifo - (wr - g_rd);
    if (frames > room) frames = room;
    for (unsigned i = 0; i < frames; i++, wr++) {
        const unsigned k = (wr & (kFifo - 1)) * 2;
        g_fifo[k] = ai[i * 2 + 1];
        g_fifo[k + 1] = ai[i * 2];
    }
    __sync_synchronize();
    g_wr = wr;
}

// Frames waiting in the FIFO plus the ones the port holds (kPortBlocks at 48 kHz, in game frames).
unsigned lm_audio_queued() {
    return g_open ? (g_wr - g_rd) + (unsigned)(kPortBlocks * kBlockSamples * g_rate / 48000) : 0;
}
unsigned lm_audio_underruns() { return g_underruns; }
