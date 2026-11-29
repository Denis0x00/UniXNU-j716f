/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared kernel <-> CoreAudio AudioServerPlugIn ABI for Lenovo TB-J716F
 * (IOKit class "J716fAudio", HAL plug-in hal/J716fAudioPlugIn.c).
 *
 * Memory types exposed by J716fAudioUserClient::clientMemoryForType():
 *   0: control page (J716fAudioControl + J716fAudioDiag @ +2048 + J716fAudioTrace @ +2560)
 *   1: stereo S16LE output ring (J716F_AUDIO_RING_FRAMES * 2 * 2 bytes = 256 KiB)
 *   2: mono   S16LE input  ring (J716F_AUDIO_RING_FRAMES * 1 * 2 bytes = 128 KiB, Stage D4)
 *
 * Sample time t lives at frame (t % ring_frames). Sample time 0 corresponds to
 * host time out_anchor_host; one frame spans (ticks_per_frame_q32 / 2^32) host ticks.
 * The plug-in mixes into the output ring and the kernel zeroes each period as it
 * drains it to Q6ASM WRITE_V2 so overlapping CoreAudio IO contexts mix cleanly. */
#ifndef J716F_AUDIO_ABI_H
#define J716F_AUDIO_ABI_H

#include <stdint.h>

#define J716F_AUDIO_CLASS          "J716fAudio"
#define J716F_AUDIO_MAGIC          0x4A374155u /* 'J7AU' */
#define J716F_AUDIO_VERSION        1u
#define J716F_AUDIO_RATE           48000u
#define J716F_AUDIO_OUT_CHANNELS   2u
#define J716F_AUDIO_IN_CHANNELS    1u
#define J716F_AUDIO_PERIOD_FRAMES  480u        /* 10 ms @ 48 kHz = 1920 B stereo S16LE */
#define J716F_AUDIO_RING_FRAMES    65536u      /* 1.365 s */

enum {
    J716fAudioMemoryControl = 0,
    J716fAudioMemoryOutput  = 1,
    J716fAudioMemoryInput   = 2,
};

enum {
    J716fAudioStartOutput  = 0,
    J716fAudioStopOutput   = 1,
    J716fAudioStartInput   = 2,
    J716fAudioStopInput    = 3,
    /* Scalar input[0]: virtual address of CoreAudio's 24 MHz host-clock constant in
     * the caller's dyld shared cache; kernel patches the shared page to 19.2 MHz. */
    J716fAudioSetHostClock = 4,
};

enum {
    J716fAudioOutputRunning = 1u << 0,
    J716fAudioInputRunning  = 1u << 1,
    J716fAudioOutputReady   = 1u << 2,
    J716fAudioInputReady    = 1u << 3,
};

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t rate;
    uint32_t out_channels;
    uint32_t in_channels;
    uint32_t period_frames;
    uint32_t ring_frames;
    uint32_t lead_frames;
    volatile uint32_t state;
    uint32_t reserved0;
    uint64_t ticks_per_frame_q32;
    volatile uint64_t out_anchor_host;
    volatile uint64_t in_anchor_host;
    volatile uint64_t out_frames;
    volatile uint64_t in_frames;
    volatile uint32_t out_late;
    volatile uint32_t in_late;
    volatile uint32_t out_seq;
    volatile uint32_t in_seq;
    volatile uint64_t out_written;
    volatile uint64_t in_written;
    volatile uint64_t out_written_host;
    volatile uint32_t out_holes;
    uint32_t reserved1;
} J716fAudioControl;

#define J716F_AUDIO_DIAG_OFFSET 2048u
#define J716F_AUDIO_DIAG_SLOTS  32u

typedef struct {
    volatile uint32_t count;
    volatile uint32_t loads;
    volatile uint32_t selector[J716F_AUDIO_DIAG_SLOTS];
    volatile uint32_t where[J716F_AUDIO_DIAG_SLOTS];
    volatile uint32_t volume_milli;
    volatile uint32_t volume_sets;
    volatile uint32_t mix_peak;
    volatile uint32_t in_misses;
    volatile int32_t  ahead_min;
    volatile int32_t  ahead_max;
    volatile int32_t  behind_min;
    volatile int32_t  behind_max;
    volatile uint32_t io_frames;
    volatile uint32_t writes;
    volatile uint32_t overlaps;
    volatile uint32_t overlap_max;
    volatile uint32_t frames_total;
    volatile uint32_t gaps;
    volatile uint32_t gap_frames;
    volatile uint32_t interval[6];
    volatile uint64_t last_end;
    volatile uint64_t last_host;
    volatile int32_t  skew_min;
    volatile int32_t  skew_max;
    volatile int32_t  io_pri;
    volatile int32_t  io_base;
    volatile int32_t  io_policy;
    volatile int32_t  io_tc;
    volatile int32_t  io_pri_min;
    volatile uint32_t io_period;
    volatile uint32_t io_computation;
    volatile uint32_t io_constraint;
    volatile uint32_t host_clock;
    volatile int32_t  host_clock_result;
} J716fAudioDiag;

#define J716F_AUDIO_TRACE_OFFSET 2560u
#define J716F_AUDIO_TRACE_SLOTS  128u

typedef struct {
    volatile uint32_t count;
    volatile uint32_t entry[J716F_AUDIO_TRACE_SLOTS][2];
} J716fAudioTrace;

#endif /* J716F_AUDIO_ABI_H */
