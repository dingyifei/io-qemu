/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What hw/arm/miband_gpu.c links against, as stand-ins for a host test. Include once, before the model file. */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "qemu/error-report.h"
#include "../../hw/arm/miband_display_memory.h"

/* ---- stubs for what the model links against (prototypes from the real headers) ---- */
#include "qemu/timer.h"
#include "../../hw/arm/miband_gpu_worker.h"
#include "../../hw/arm/miband_lcdc.h"
int qemu_loglevel = ~0;
/* log lines are counted by their first words; GPU_TEST_LOG=1 in the environment also prints them */
static unsigned log_unrendered, log_assumed;
void qemu_log(const char *fmt, ...)
{
    log_unrendered += !strncmp(fmt, "gpu-unrendered:", 15);
    log_assumed += !strncmp(fmt, "gpu-assumed:", 12);
    if (getenv("GPU_TEST_LOG")) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
}
void error_report(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr); }
bool miband_gpu_det_active;
void miband_gpu_det_source(const uint8_t *p, unsigned bytes, int x, int y) { (void)p; (void)bytes; (void)x; (void)y; }
void miband_gpu_det_target_read(const uint8_t *p, unsigned bytes) { (void)p; (void)bytes; }
void miband_gpu_det_target_written(const uint8_t *p, unsigned bytes) { (void)p; (void)bytes; }
void miband_gpu_det_submit_end(uint32_t cmd_address) { (void)cmd_address; }
void miband_gpu_det_pause(bool on) { (void)on; }
int64_t qemu_clock_get_ns(QEMUClockType type) { (void)type; return 0; }
static int irq_level = -1, irq_sets;
void qemu_set_irq(qemu_irq irq, int level) { (void)irq; irq_level = level; irq_sets++; }
bool miband_display_normalize(uint32_t a, size_t l, uint32_t r, uint32_t p, MiBandDisplayRange *o) { (void)a; (void)l; (void)r; (void)p; (void)o; return false; }
bool miband_display_ranges_overlap(const MiBandDisplayRange *a, const MiBandDisplayRange *b) { (void)a; (void)b; return false; }
void miband_display_memory_note_write(uint32_t a, size_t l) { (void)a; (void)l; }
MiBandGpuWorker *miband_gpu_worker_new(void) { return NULL; }
void miband_gpu_worker_free(MiBandGpuWorker *w) { (void)w; }
void miband_gpu_worker_reset(MiBandGpuWorker *w) { (void)w; }
void miband_lcdc_queue_gpu_frame(MiBandLcdc *l, const uint8_t *s, uint32_t a, uint32_t f, uint32_t st, unsigned sk) { (void)l; (void)s; (void)a; (void)f; (void)st; (void)sk; }


