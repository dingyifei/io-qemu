/* SPDX-License-Identifier: GPL-2.0-or-later */
/* One GPU model file as a library for gpu_replay.c: GPU_MODEL_C names it. Built twice, once per model file (run-gpu-replay.sh). */
#include "gpu_test_host.h"
#include GPU_MODEL_C

static MiBandGpu gpu;
void replay_init(uint8_t *(*memory)(void *, uint32_t, size_t, bool), void *opaque, bool per_pixel);
bool replay_command(uint32_t address, uint32_t bytes);
bool replay_draw(const uint8_t *data, size_t bytes, bool rectangle);
uint32_t *replay_states(size_t *count);
unsigned replay_unrendered(void);

void replay_init(uint8_t *(*memory)(void *, uint32_t, size_t, bool), void *opaque, bool per_pixel)
{
    miband_gpu_init(&gpu, NULL, 0, NULL, 0, false, true);
    miband_gpu_set_bus(&gpu, 0x401f0000, 0x265, 0x2002, 0x420, 0, opaque, memory);
    gpu.acknowledged = 32;             /* past the first completions: the fast path, as in almost all of a run */
    gpu.paint_reference = per_pixel;
}
bool replay_command(uint32_t address, uint32_t bytes) { gpu.cmd_address = address; gpu.cmd_size = bytes / 8; return gpu_run_command(&gpu); }
bool replay_draw(const uint8_t *data, size_t bytes, bool rectangle) { return gpu_draw(&gpu, data, bytes, rectangle); }
uint32_t *replay_states(size_t *count) { *count = ARRAY_SIZE(gpu.states); return gpu.states; }
unsigned replay_unrendered(void) { return gpu_unrend_total; }
