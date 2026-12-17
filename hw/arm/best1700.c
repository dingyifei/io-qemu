/* BEST1700 execution with optional AP secure-world boot.
 *
 * AP/TEE share one Cortex-M55, CP has a second M55 and BTH uses Cortex-M33.
 * CP and BTH can be held and released through their hardware reset controls.
 * RPMsg transport is guest-owned in hardware mode. HIFI4 remains
 * an endpoint until a CPU backend is available. Image identity and all firmware addresses are
 * supplied by the launcher/profile; this file contains no Watch-specific
 * hook addresses.
 */
#include "qemu/osdep.h"
#include "bes_runtime_config.h"
#include "ours_btc_air.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/split-irq.h"
#include "hw/arm/armv7m.h"
#include "target/arm/idau.h"
#include "hw/arm/boot.h"
#include "target/arm/cpu.h"
#include "hw/boards.h"
#include "hw/qdev-clock.h"
#include "hw/qdev-properties.h"
#include "hw/irq.h"
#include "exec/address-spaces.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qemu/bswap.h"
#include "qom/object.h"
#include "sysemu/reset.h"
#include "sysemu/sysemu.h"
#include "sysemu/runstate-action.h"
#include "miband_display_bridge.h"
#include "miband_lcdc.h"
#include "miband_gpu.h"
#include "miband_gpu_detect.h"
#include "miband_panel_device.h"
#include "best1700_ispi.h"
#include "best1700_ispi_bus.h"
#include "best1700_spi.h"
#include "best1700_apb_window.h"
#include "best1700_uart.h"
#include "best1700_aon.h"
#include "best1700_memsc.h"
#include "best1700_bth.h"
#include "best1700_btc_cmu.h"
#include "best1700_btc_aon.h"
#include "best1700_btc_power.h"
#include "best1700_bth_power.h"
#include "best1700_btc_cpudump.h"
#include "best1700_btc_gpio.h"
#include "best1700_btc_modem.h"
#include "best1700_rf_matrix.h"
#include "best1700_btc_baseband.h"
#include "best1700_cache.h"
#include "best1700_bth_timing.h"
#include "best1700_bth_memsc.h"
#include "best1700_cmu_clock.h"
#include "best1700_i2c.h"
#include "best1700_dsi.h"
#include "best1700_gpio.h"
#include "ours_live.h"
#include "best1700_sdhci.h"
#include "best1700_tgu.h"
#include "best1700_flash.h"
#include "ours_nand.h"
#include "ours_regstub.h"
#include "ours_fwprofile.h"
#include "best1700_psram.h"
#include "best1700_page_spy.h"
#include "best1700_mpc.h"
#include "best1700_tz_trigger.h"
#include "best1700_sec.h"
#include "best1700_master_gate.h"
#include "best1700_hifi4_endpoint.h"
#include "best1700_cp.h"
#include "best1700_sys_bth_ipc.h"
#include "best1700_btc_ipc.h"
#include "best1700_hci_router.h"
#include "s4_snapshot.h"
#include "best1700_dma.h"
#include "best1700_m55_ipc.h"
#include "miband_emmc.h"
#include "cw221x.h"
#include "sc89620.h"
#include "miband_store.h"
#include "miband_net.h"
#include "ours_codec_mic.h"   /* the microphone: 0x50300000, H100 to H104 */

#define TYPE_MIBAND_BEST1700 MACHINE_TYPE_NAME("miband-best1700")
OBJECT_DECLARE_SIMPLE_TYPE(Best1700MachineState, MIBAND_BEST1700)

#define BEST1700_CORE_COUNT 3
#define BEST1700_IMAGE_COUNT 4
#define BEST1700_FLASH_SIZE 0x01000000u
#define BEST1700_BTH_FLASH_NC_BASE 0x28000000u
#define BEST1700_BTH_FLASH_BASE 0x2c000000u
#define BEST1700_BTH_FLASHX_BASE 0x0c000000u
#define BEST1700_RAM_BASE 0x20000000u
#define BEST1700_RAM_SIZE 0x08000000u
#define BEST1700_M55_DTCM_AXI_BASE 0x21000000u
#define BEST1700_M55C1_DTCM_AXI_BASE 0x21c00000u
#define BEST1700_M55_DTCM_SIZE 0x00400000u
#define BEST1700_PSRAM_BASE 0x18000000u
#define BEST1700_PSRAM_SIZE 0x04000000u
#define BEST1700_SYS_SRAM_BASE 0x02000000u
#define BEST1700_SYS_SRAM_DATA_BASE 0x22000000u
#define BEST1700_SYS_SRAM_BANK_SIZE 0x00100000u
#define BEST1700_SYS_SRAM_BANKS 8
#define BEST1700_FLASH_MPC_BASE 0x40054000u
#define BEST1700_PSRAM_MPC_BASE 0x40056000u
#define BEST1700_SRAM_MPC_BASE 0x4005a000u
#define BEST1700_SRAM_MPC_STRIDE 0x00002000u
#define BEST1700_SHARED_BASE 0x23c00000u
#define BEST1700_SHARED_SIZE 0x00040000u
#define BEST1700_DOORBELL_BASE 0x60080000u
#define BEST1700_DOORBELL_SIZE 0x00010000u
#define BEST1700_AON_CMU_BASE 0x40080000u
#define BEST1700_AON_WDT_BASE 0x40082000u
#define BEST1700_AON_TIMER0_BASE 0x40083000u
#define BEST1700_AON_TIMER1_BASE 0x40084000u
#define BEST1700_SYS_TIMER0_BASE 0x40002000u
#define BEST1700_SLOW_TIMER_HZ 16384u
#define BEST1700_FAST_TIMER_HZ 6000000u
#define BEST1700_AON_PSC_BASE 0x40085000u
#define BEST1700_AON_GENERIC_BASE 0x40081000u
#define BEST1700_AON_GENERIC_SIZE 0x00010000u
#define BEST1700_AON_WINDOW_SIZE 0x00001000u
#define BEST1700_LOW_RAM_BASE 0x00100000u
#define BEST1700_LOW_RAM_SIZE 0x00100000u
#define BEST1700_SYSCTRL_BASE 0x40000000u
#define BEST1700_SYSCTRL_SIZE 0x00010000u
#define BEST1700_SYS_PERIPH_BASE 0x40100000u
#define BEST1700_SYS_PERIPH_SIZE 0x00300000u
#define BEST1700_BTH_PERIPH_BASE 0x50000000u
#define BEST1700_BTH_PERIPH_SIZE 0x00200000u
#define BEST1700_ISPI_BASE 0x4000a000u
#define BEST1700_ISPI_SIZE 0x00000100u
#define BEST1700_AP_BASE 0x10000000u
#define BEST1700_STUB_PC (BEST1700_RAM_BASE + 0x101u)
#define BEST1700_DISPLAY_WIDTH 480
#define BEST1700_DISPLAY_HEIGHT 480
#define BEST1700_LCDC_BASE 0x401c0000u
#define BEST1700_LCDC_SIZE 0x00000400u
#define BEST1700_LCDC_IRQ 27
#define BEST1700_DSI_BASE 0x401d0000u
#define BEST1700_DSI_IRQ 28
#define BEST1700_GPU_BASE 0x401f0000u
#define BEST1700_GPU_SIZE 0x00001000u
#define BEST1700_GPU_IRQ 33
#define BEST1700_FLASH_CTRL_BASE 0x40190000u
#define BEST1700_PSRAM_CTRL_BASE 0x40320000u
#define BEST1700_DMA0_IRQ 37
#define BEST1700_DMA1_IRQ 38
#define BEST1700_DMA0_OFFSET 0x000a0000u
#define BEST1700_DMA1_OFFSET 0x000a8000u
#define BEST1700_DMA_SIZE 0x00008000u
#define BEST1700_DMA0_ALIAS_BASE 0x400a0000u
#define BEST1700_DMA1_ALIAS_BASE 0x400a8000u
#define BEST1700_DMA_REG_BYTES 0x00000800u
#define BEST1700_DMA_CHANNELS 6
#define BEST1700_DMA_CH_BASE 0x00000100u
#define BEST1700_DMA_CH_STRIDE 0x00000020u
#define BEST1700_DMA_CH_SRC 0x00000000u
#define BEST1700_DMA_CH_DST 0x00000004u
#define BEST1700_DMA_CH_LLI 0x00000008u
#define BEST1700_DMA_CH_CONTROL 0x0000000cu
#define BEST1700_DMA_CH_CFG 0x00000010u
#define BEST1700_DMA_INT_STATUS 0x00000000u
#define BEST1700_DMA_INT_TC_STATUS 0x00000004u
#define BEST1700_DMA_INT_TC_CLEAR 0x00000008u
#define BEST1700_DMA_INT_ERR_STATUS 0x0000000cu
#define BEST1700_DMA_INT_ERR_CLEAR 0x00000010u
#define BEST1700_DMA_RAW_TC_STATUS 0x00000014u
#define BEST1700_DMA_RAW_ERR_STATUS 0x00000018u
#define BEST1700_DMA_ENABLED_CHANNELS 0x0000001cu
#define BEST1700_DMA_CONFIG 0x00000030u
#define BEST1700_DMA_DESCRIPTOR_BYTES 16u
#define BEST1700_DMA_TICK_NS 1000
/* AP NAND controller 2 (request 0x1d): the AP programs the DMA port as
 * 0x40198008, the device pops RX bytes at its RX FIFO register +0x10. */
#define BEST1700_NAND_DMA_PORT 0x40198008u
#define BEST1700_NAND_RX_FIFO 0x40198010u
/*
 * HARNESS ASSUMPTION H88 (EMU-ONLY, off unless OURS_DMA2=1): a third general DMA
 * instance on the AP core, with the same register layout and six channels as
 * DMA0/DMA1.  Its base address and NVIC line are the profile keys dma2.base and
 * dma2.irq (docs/fwprofile.md); the switch without them is a start error.  A
 * guest that drives the NAND controller's RX/TX DMA through this instance gets
 * the same NAND port handling as on DMA0.  GUESS: the secure attribute of this
 * instance follows controller 0's policy.  State is file-scope (not in the S4
 * tables; a snapshot with the switch set is refused).
 */
static hwaddr ours_dma2_offset;   /* dma2.base - BEST1700_SYS_PERIPH_BASE */
static bool ours_dma2_on;
static void *ours_dma2_core;
static uint32_t ours_dma2_regs[BEST1700_DMA_REG_BYTES / sizeof(uint32_t)];
static uint32_t ours_dma2_pending;
static qemu_irq ours_dma2_irq;
#define DMA_REGS(core, dma) ((dma) == 2 ? ours_dma2_regs : (core)->dma_regs[(dma)])
#define DMA_PENDING(core, dma) (*((dma) == 2 ? &ours_dma2_pending : &(core)->dma_pending[(dma)]))
#define DMA_COUNT(core) ((ours_dma2_on && (void *)(core) == ours_dma2_core) ? 3u : 2u)
#define BEST1700_UART_SIZE 0x00001000u
#define BEST1700_UART0_BASE 0x4000b000u
#define BEST1700_UART1_BASE 0x4000c000u
#define BEST1700_UART2_BASE 0x40011000u
#define BEST1700_I2C_COUNT 5

static const hwaddr best1700_page_spy_base[] = {
    0x40042000, 0x40044000, 0x40046000, 0x40048000,
    0x4004a000, 0x4004c000, 0x4004e000, 0x40050000,
    0x40055000, 0x40057000, 0x40059000, 0x4005b000,
    0x4005d000, 0x4005f000, 0x40061000, 0x40063000,
    0x40065000, 0x40067000, 0x40069000, 0x4006b000,
};

static bool best1700_doorbell_overlaps_aon(uint32_t base)
{
    /* Keep legacy command lines that still pass 0x40080000 from shadowing
     * the AON CMU/WDT/timer apertures.  The profile's synthetic doorbells
     * use BEST1700_DOORBELL_BASE by default. */
    return base < BEST1700_AON_TIMER1_BASE + BEST1700_AON_WINDOW_SIZE &&
           base + BEST1700_DOORBELL_SIZE > BEST1700_AON_CMU_BASE;
}

typedef struct Best1700Core {
    ARMv7MState cpu;
    MemoryRegion space;
    AddressSpace address_space;
    AddressSpace flash_storage_as;
    MiBandStore *nor_store;
    uint32_t nor_store_offset;
    uint32_t nor_store_size;
    Best1700SecState *dma_sec;
    qemu_irq dma_irq[2];
    QEMUTimer *dma_timer;
    MemoryRegion flash;
    MemoryRegion flash_nc;
    MemoryRegion flash_x;
    MemoryRegion bth_flash_x;
    MemoryRegion bth_ram[2];
    MemoryRegion bth_cache[2];
    MemoryRegion bth_flash_controller_view;
    MemoryRegion bth_timing_cmu;
    MemoryRegion bth_memsc_cmu;
    MemoryRegion bth_i2c[BEST1700_I2C_COUNT];
    MemoryRegion bth_spi[2];
    MemoryRegion bth_timers[BEST1700_BTH_TIMING_COUNT];
    MemoryRegion shared_sys_ram[4];
    MemoryRegion sys_bth_ipc_bank[2];
    MemoryRegion ram;
    MemoryRegion dtcm_axi;
    MemoryRegion itcm_axi;
    MemoryRegion psram;
    MemoryRegion psram_nc;
    MemoryRegion low_ram;
    MemoryRegion secure_itcm;
    MemoryRegion secure_dtcm;
    MemoryRegion secure_peripherals;
    MemoryRegion sysctrl;
    MemoryRegion sys_periph;
    MemoryRegion sys_ispi;
    MemoryRegion dma0_alias;
    MemoryRegion dma1_alias;
    Best1700ApbWindow bth_periph;
    Best1700Uart uart0;
    Best1700Uart uart1;
    Best1700Uart uart2;
    Best1700Aon aon_cmu;
    Best1700Aon aon_wdt;
    Best1700Aon aon_timer0;
    Best1700Aon aon_timer1;
    Best1700Aon sys_timer0;
    Best1700Aon aon_psc;
    Best1700Aon aon_generic;
    MemoryRegion vectors;
    MemoryRegion shared;
    MemoryRegion doorbell;
    const char *name;
    uint32_t flash_base;
    uint32_t code_offset;
    uint32_t boot_rom_size;
    uint32_t boot_sp;
    uint32_t boot_pc;
    bool image_loaded;
    bool ready;
    bool secure_boot;
    bool real_bth;
    bool real_cp;
    bool real_btc;
    bool nand_rx_dma;
    void *peer_reset_opaque;
    void (*peer_reset_done)(void *opaque);
    bool peer_needs_reset;
    bool peer_waiting;
    bool peer_running;
    bool peer_reset_pending;
    bool peer_held;
    uint64_t peer_reset_generation;
    uint32_t sysctrl_regs[BEST1700_SYSCTRL_SIZE / sizeof(uint32_t)];
    uint32_t sysctrl_reads;
    uint32_t sysctrl_writes;
    Best1700Memsc *sys_memsc;
    Best1700Hifi4Endpoint *hifi4;
    Best1700M55Ipc *m55_ipc;
    uint64_t fast_ticks;
    int64_t fast_epoch_ns;
    uint32_t sys_periph_reads;
    uint32_t sys_periph_writes;
    uint32_t dma_reads;
    uint32_t dma_writes;
    uint32_t dma_regs[2][BEST1700_DMA_REG_BYTES / sizeof(uint32_t)];
    uint32_t dma_pending[2];
} Best1700Core;

/* Each bus view refers to the same controller storage and CMU. */
typedef struct Best1700BtcView {
    MemoryRegion ram;
    MemoryRegion ramrun[2];
    MemoryRegion exchange;
    MemoryRegion cmu;
    MemoryRegion uart;
    MemoryRegion aon;
    MemoryRegion retention;
    MemoryRegion power;
    MemoryRegion cpudump;
    MemoryRegion gpio;
    MemoryRegion modem;
    MemoryRegion baseband;
    MemoryRegion ipc[BEST1700_BTC_IPC_BANKS];
    MemoryRegion dma;
} Best1700BtcView;

typedef struct Best1700Channel {
    uint32_t shared_base;
    uint32_t doorbell;
    uint16_t vring_size;
    uint32_t tx_count;
    uint32_t rx_count;
    uint32_t resets;
    bool registered;
    bool ready;
    bool shutdown;
} Best1700Channel;

struct Best1700MachineState {
    MachineState parent_obj;
    Best1700Core core[BEST1700_CORE_COUNT];
    Best1700Core btc_core;
    Best1700BtcView btc_view[BEST1700_CORE_COUNT + 1];
    Best1700BtcCmu btc_cmu;
    Best1700BtcAon btc_aon;
    Best1700BtcPower btc_power;
    bool btc_ipc_wake;
    Best1700BtcCpudump btc_cpudump;
    Best1700BtcGpio btc_gpio;
    Best1700BtcModem btc_modem;
    Best1700RfMatrix rf_matrix;
    MemoryRegion rf_matrix_view[BEST1700_CORE_COUNT];
    Best1700BtcBaseband btc_baseband;
    Best1700BtcIpc btc_ipc;
    Best1700HciRouter *hci_router;
    char *bt_backend, *bt_mailbox;
    Notifier bt_exit;
    bool bt_initial_reset_seen;
    uint32_t hci_trace_table_offset;
    /* FA (HARNESS ASSUMPTION H58, off by default): LE advertising-enable completion fault options. The rules are the
     * comment above best1700_fa_adv_scan. */
    struct {
        bool on;                 /* armed: status_set || delay_ms != 0 (FIRST_ONLY alone never arms) */
        bool status_set;         /* OURS_BTC_ADV_STATUS set and non-empty */
        uint8_t status;
        uint32_t delay_ms;       /* OURS_BTC_ADV_DELAY_MS, 0 = no delay (unset, empty or "0") */
        bool first_only;         /* OURS_BTC_ADV_FIRST_ONLY=1 */
        unsigned seen;           /* 0x2039 enable completions seen so far */
        int cmd_enable;          /* enable byte of the last CP->BTC 0x2039 command, -1 = none seen since arming or reset */
        QEMUTimer *timer;        /* exists only when delay_ms != 0; the hold itself is the SYS lane-0 bit of rx_hold in the IPC device */
    } fa_adv;
    Best1700Dma btc_dma;
    Best1700Dma bth_dma[2];
    MemoryRegion btc_ram;
    MemoryRegion btc_exchange;
    Best1700Uart btc_uart;
    bool btc_real_boot;
    uint32_t btc_cal_ref_hz;
    uint32_t btc_lpo_hz;
    uint32_t btc_correction_ns;
    uint32_t btc_cpudump_sample_ns;
    MemoryRegion shared_storage;
    MemoryRegion system_view;
    MemoryRegion bth_flash_view[3];
    Best1700Bth bth;
    Best1700BthPower bth_power;
    MemoryRegion bth_power_view[BEST1700_CORE_COUNT + 1];
    qemu_irq *bth_irq;
    bool bth_irq_level[128];
    bool bth_cmu_reset;
    bool bth_wake_aggregate;
    Best1700SysBthIpc sys_bth_ipc;
    Best1700Cache bth_cache[2];
    Best1700BthTiming bth_timing;
    Best1700Spi bth_spi[2];
    Best1700BthMemsc bth_memsc;
    bool bth_real_boot;
    bool cp_real_boot;
    Best1700Cp cp_control;
    Best1700M55Ipc m55_ipc;
    MemoryRegion cp_psram_view;
    MemoryRegion cp_itcm_view;
    MemoryRegion cp_dtcm_view;
    MemoryRegion cp_ap_itcm_view;
    MemoryRegion cp_ap_dtcm_view;
    MemoryRegion cp_sys_sram[2];
    MemoryRegion cp_sram_master_view;
    Best1700MasterGate cp_psram_gate;
    Best1700MasterGate cp_ap_itcm_gate;
    Best1700MasterGate cp_ap_dtcm_gate;
    Best1700MasterGate cp_sram_gate[BEST1700_SYS_SRAM_BANKS];
    Notifier machine_done;
    Best1700I2CState i2c[BEST1700_I2C_COUNT];
    Best1700I2CState bth_i2c[BEST1700_I2C_COUNT];
    Best1700DsiState dsi;
    Best1700GpioState gpio;
    Best1700GpioState bth_gpio; /* HARNESS (OURS_IMU_SAMPLES): the BTH core's own GPIO block, for the IMU INT1 line only */
    Best1700SdhciState emmc;
    Best1700TguState tgu;
    Best1700FlashState flash_controller;
    Best1700FlashState bth_flash_controller;
    Best1700PsramState psram_controller;
    Best1700PageSpyState page_spy[G_N_ELEMENTS(best1700_page_spy_base)];
    Best1700TzTriggerState tz_trigger;
    Best1700SecState sec;
    Best1700MpcState flash_mpc;
    Best1700MpcState psram_mpc;
    Best1700MpcState sram_mpc[BEST1700_SYS_SRAM_BANKS];
    MemoryRegion sram_storage[BEST1700_SYS_SRAM_BANKS];
    MemoryRegion sram_data[BEST1700_SYS_SRAM_BANKS];
    MemoryRegion itcm_storage;
    MemoryRegion itcm_ram;
    MemoryRegion itcm_vectors;
    MemoryRegion dtcm_storage;
    MemoryRegion emmc_dma;
    char *emmc_drive;
    uint32_t panel_te_pin;
    uint32_t lcdc_transfer_us;
    char *panel_read_responses;
    GBytes *panel_reads[256];
    Best1700Memsc sys_memsc;
    Best1700Memsc aon_memsc;
    Clock *sysclk;
    Clock *refclk;
    char *cp_image;
    char *bth_image;
    char *bth_nor_state;
    uint32_t bth_nor_state_offset;
    uint32_t bth_nor_state_size;
    char *tee_image;
    char *nor_image;
    char *audio_image;
    char *audio_endpoint_profile;
    Best1700Hifi4Endpoint *hifi4;
    bool dsp_reset_asserted;
    bool dsp_started;
    uint32_t dsp_runstall;
    uint32_t dsp_core_wait;
    uint32_t dsp_vector;
    char *profile_id;
    char *netdev;
    char *core_status;
    char *ipc_status;
    uint32_t boot_sp;
    uint32_t boot_pc;
    uint32_t boot_rom_size;
    bool workers_started;
    bool secure_boot;
    Best1700Channel channels[4];
    MiBandDisplayBridge *display_bridge;
    MiBandPanelDevice *panel;
    MiBandLcdc lcdc;
    MiBandGpu gpu;
    MemoryRegion gpu_region;
    MemoryRegion lcdc_region;
    MemoryRegion ispi_region;
    Best1700Ispi ispi;
    uint32_t image_flash_base[BEST1700_IMAGE_COUNT];
    uint32_t image_code_offset[BEST1700_IMAGE_COUNT];
    uint32_t image_entry[BEST1700_IMAGE_COUNT];
    uint32_t shared_base;
    uint32_t doorbell_base;
    uint32_t display_frame;
    uint32_t lcdc_writes;
    uint32_t aon_timer;
};

/* Display frames come exclusively from the guest LCDC/panel path.  The
 * emulator deliberately does not synthesize a watch face or application UI.
 */
static void best1700_panel_present(void *opaque, const uint8_t *pixels,
                                   unsigned width, unsigned height)
{
    Best1700MachineState *s = opaque;
    s->display_frame++;
    miband_display_bridge_present(s->display_bridge, pixels, width, height);
}

static int best1700_panel_read(void *opaque, uint8_t command, uint8_t *data,
                               size_t capacity)
{
    Best1700MachineState *s = opaque;
    gsize length;
    const void *bytes;

    if (!s->panel_reads[command]) {
        return -1;
    }
    bytes = g_bytes_get_data(s->panel_reads[command], &length);
    length = MIN(length, capacity);
    memcpy(data, bytes, length);
    return length;
}

static bool best1700_panel_write(void *opaque, uint8_t command,
                                 const uint8_t *data, size_t length)
{
    Best1700MachineState *s = opaque;
    MiBandPanelEndpoint panel = miband_panel_endpoint(s->panel);
    MiBandPanelReply reply = panel.command(panel.opaque, command, false);

    /* The compatibility endpoint implements power/GRAM state. Vendor
     * configuration parameters are retained by neither endpoint nor SoC. */
    if (reply.reset_transfer) {
        miband_lcdc_async_reset(&s->lcdc);
    }
    return true;
}

static void best1700_panel_te(void *opaque)
{
    Best1700MachineState *s = opaque;
    if (s->panel_te_pin < 96) {
        miband_lcdc_note_te(&s->lcdc);
        best1700_gpio_set_input(&s->gpio, s->panel_te_pin, false);
        best1700_gpio_set_input(&s->gpio, s->panel_te_pin, true);
        best1700_gpio_set_input(&s->gpio, s->panel_te_pin, false);
    }
}

static void best1700_get_lcdc_transfer_us(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    uint32_t value = MIBAND_BEST1700(obj)->lcdc_transfer_us;
    visit_type_uint32(v, name, &value, errp);
}

/* Model policy, not a measured DSI rate: 0 completes a requested frame on
 * the next 60 Hz tick; N completes it N us after FRAME_START. */
static void best1700_set_lcdc_transfer_us(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t value;
    if (s->workers_started) {
        error_setg(errp, "lcdc-transfer-us is startup-only");
        return;
    }
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value > 100000) {
        error_setg(errp, "lcdc-transfer-us must be at most 100000");
        return;
    }
    s->lcdc_transfer_us = value;
}

static void best1700_get_panel_te_pin(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    uint32_t pin = MIBAND_BEST1700(obj)->panel_te_pin;
    visit_type_uint32(v, name, &pin, errp);
}

static void best1700_set_panel_te_pin(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t pin;
    if (s->workers_started) {
        error_setg(errp, "panel-te-pin is startup-only");
        return;
    }
    if (!visit_type_uint32(v, name, &pin, errp)) {
        return;
    }
    if (pin >= 96) {
        error_setg(errp, "panel-te-pin must be a GPIO in 0..95");
        return;
    }
    s->panel_te_pin = pin;
}

static char *best1700_get_panel_reads(Object *obj, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    return g_strdup(s->panel_read_responses ? s->panel_read_responses : "");
}

static void best1700_get_btc_frequency(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t value = !strcmp(name, "btc-lpo-hz") ? s->btc_lpo_hz :
                                                s->btc_cal_ref_hz;
    visit_type_uint32(v, name, &value, errp);
}

static void best1700_set_btc_frequency(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    bool lpo = !strcmp(name, "btc-lpo-hz");
    uint32_t value;

    if (s->workers_started) {
        error_setg(errp, "%s is startup-only", name);
        return;
    }
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!value || value > (lpo ? 1000000 : 1000000000)) {
        error_setg(errp, "%s is outside the supported frequency range", name);
        return;
    }
    if (lpo) {
        s->btc_lpo_hz = value;
    } else {
        s->btc_cal_ref_hz = value;
    }
}

static void best1700_get_btc_correction_ns(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    visit_type_uint32(v, name, &s->btc_correction_ns, errp);
}

static void best1700_set_btc_correction_ns(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t value;

    if (s->workers_started) {
        error_setg(errp, "%s is startup-only", name);
        return;
    }
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!value || value > 1000000000u) {
        error_setg(errp, "%s must be between 1 and 1000000000", name);
        return;
    }
    s->btc_correction_ns = value;
}

static void best1700_get_btc_cpudump_sample_ns(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    visit_type_uint32(v, name, &s->btc_cpudump_sample_ns, errp);
}

static void best1700_set_btc_cpudump_sample_ns(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t value;

    if (s->workers_started) {
        error_setg(errp, "%s is startup-only", name);
        return;
    }
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!value || value > 1000000000u) {
        error_setg(errp, "%s must be between 1 and 1000000000", name);
        return;
    }
    s->btc_cpudump_sample_ns = value;
}

static char *best1700_get_emmc_drive(Object *obj, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    return g_strdup(s->emmc_drive ? s->emmc_drive : "");
}

static bool best1700_get_secure_boot(Object *obj, Error **errp)
{
    return MIBAND_BEST1700(obj)->secure_boot;
}

static bool best1700_get_bth_real_boot(Object *obj, Error **errp)
{
    return MIBAND_BEST1700(obj)->bth_real_boot;
}

static void best1700_set_bth_real_boot(Object *obj, bool value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);

    if (s->workers_started) {
        error_setg(errp, "bth-real-boot is startup-only");
        return;
    }
    s->bth_real_boot = value;
}

static bool best1700_get_cp_real_boot(Object *obj, Error **errp)
{
    return MIBAND_BEST1700(obj)->cp_real_boot;
}

static void best1700_set_cp_real_boot(Object *obj, bool value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);

    if (s->workers_started) {
        error_setg(errp, "cp-real-boot is startup-only");
        return;
    }
    s->cp_real_boot = value;
}

static bool best1700_get_btc_real_boot(Object *obj, Error **errp)
{
    return MIBAND_BEST1700(obj)->btc_real_boot;
}

static void best1700_set_btc_real_boot(Object *obj, bool value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);

    if (s->workers_started) {
        error_setg(errp, "btc-real-boot is startup-only");
        return;
    }
    s->btc_real_boot = value;
}

static void best1700_set_secure_boot(Object *obj, bool value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "secure-boot is startup-only");
        return;
    }
    s->secure_boot = value;
}

static void best1700_set_emmc_drive(Object *obj, const char *value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "emmc-drive is startup-only");
        return;
    }
    g_free(s->emmc_drive);
    s->emmc_drive = g_strdup(value);
}

static void best1700_set_panel_reads(Object *obj, const char *value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    GBytes *reads[256] = {0};
    g_auto(GStrv) entries = g_strsplit(value, ";", -1);

    if (s->workers_started) {
        error_setg(errp, "panel-read-responses is startup-only");
        return;
    }
    for (unsigned i = 0; *value && entries[i]; i++) {
        const char *entry = entries[i];
        size_t length = strlen(entry);
        uint8_t bytes[122];
        int command;
        if (length < 5 || length > 3 + sizeof(bytes) * 2 ||
            entry[2] != ':' || (length - 3) % 2 ||
            !g_ascii_isxdigit(entry[0]) || !g_ascii_isxdigit(entry[1])) {
            goto invalid;
        }
        command = (g_ascii_xdigit_value(entry[0]) << 4) |
                   g_ascii_xdigit_value(entry[1]);
        if (reads[command]) {
            goto invalid;
        }
        for (size_t j = 3; j < length; j += 2) {
            if (!g_ascii_isxdigit(entry[j]) || !g_ascii_isxdigit(entry[j + 1])) {
                goto invalid;
            }
            bytes[(j - 3) / 2] = (g_ascii_xdigit_value(entry[j]) << 4) |
                                 g_ascii_xdigit_value(entry[j + 1]);
        }
        reads[command] = g_bytes_new(bytes, (length - 3) / 2);
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(reads); i++) {
        g_clear_pointer(&s->panel_reads[i], g_bytes_unref);
        s->panel_reads[i] = reads[i];
    }
    g_free(s->panel_read_responses);
    s->panel_read_responses = g_strdup(value);
    return;

invalid:
    for (unsigned i = 0; i < G_N_ELEMENTS(reads); i++) {
        g_clear_pointer(&reads[i], g_bytes_unref);
    }
    error_setg(errp, "panel-read-responses requires unique CC:HEX entries "
                     "separated by semicolons (1..122 response bytes)");
}

static uint64_t best1700_lcdc_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1700MachineState *s = opaque;
    uint64_t result = 0;
    if (!miband_lcdc_read(&s->lcdc, BEST1700_LCDC_BASE + addr, size, &result)) {
        return 0;
    }
    return result;
}

static uint8_t *best1700_graphics_memory(void *opaque, uint32_t address,
                                        size_t length, bool write,
                                        MemTxAttrs attrs)
{
    Best1700MachineState *s = opaque;
    MemoryRegion *first_region = NULL;
    hwaddr first_offset = 0;
    size_t checked = 0;

    if (!length || length > UINT64_C(0x100000000) - address) {
        return NULL;
    }
    /* A TGU/MPC translation ends at a protection granule, not necessarily
     * the end of contiguous RAM. Validate every segment before exposing
     * one contiguous frame pointer; never bypass a gate or read MMIO.
     * Retain existing unspecified bus attributes: LCDC DMA security-control
     * attribution is not modeled yet and must not be inferred from a CPU.
     */
    while (checked < length) {
        hwaddr offset, available = length - checked;
        MemoryRegion *region = address_space_translate(&s->core[0].address_space,
            (hwaddr)address + checked, &offset, &available, write,
            attrs);

        if (!region || !memory_region_is_ram(region) || !available ||
            (write && region->readonly) ||
            offset > memory_region_size(region) ||
            available > memory_region_size(region) - offset) {
            return NULL;
        }
        if (!first_region) {
            first_region = region;
            first_offset = offset;
        } else if (region != first_region || offset != first_offset + checked) {
            return NULL;
        }
        checked += available;
    }
    return memory_region_get_ram_ptr(first_region) + first_offset;
}

static uint8_t *best1700_display_memory(void *opaque, uint32_t address,
                                       size_t length)
{
    return best1700_graphics_memory(opaque, address, length, false,
                                    MEMTXATTRS_UNSPECIFIED);
}

static uint8_t *best1700_gpu_memory(void *opaque, uint32_t address,
                                   size_t length, bool write)
{
    Best1700MachineState *s = opaque;

    return best1700_graphics_memory(s, address, length, write,
                                    best1700_sec_gpu_attrs(&s->sec));
}

static uint64_t best1700_gpu_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1700MachineState *s = opaque;
    uint64_t value = 0;

    if (!miband_gpu_read(&s->gpu, BEST1700_GPU_BASE + addr, size, &value)) {
        qemu_log_mask(LOG_UNIMP, "best1700 GPU read offset=0x%" HWADDR_PRIx
                      " size=%u\n", addr, size);
    }
    return value;
}

static void best1700_gpu_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    Best1700MachineState *s = opaque;

    if (!miband_gpu_write(&s->gpu, BEST1700_GPU_BASE + addr, size, value)) {
        qemu_log_mask(LOG_UNIMP, "best1700 GPU write offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n", addr, size, value);
    }
}

static const MemoryRegionOps best1700_gpu_ops = {
    .read = best1700_gpu_read,
    .write = best1700_gpu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void best1700_lcdc_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size)
{
    Best1700MachineState *s = opaque;
    s->lcdc_writes++;
    if (s->lcdc_writes <= 64) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 LCDC write offset=0x%03" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n",
                      addr, size, value);
    }
    miband_lcdc_write(&s->lcdc, BEST1700_LCDC_BASE + addr, size, value);
}

static const MemoryRegionOps best1700_lcdc_ops = {
    .read = best1700_lcdc_read,
    .write = best1700_lcdc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static bool best1700_battery_devices(Cw221xState **gauge,
                                    Sc89620State **charger, Error **errp)
{
    bool ambiguous;
    Object *fuel = object_resolve_path_type("", TYPE_CW221X, &ambiguous);
    Object *supply = object_resolve_path_type("", TYPE_SC89620, &ambiguous);

    /* The board owns device placement and IDs. Resolve only a unique pair of
     * compatible devices, never a firmware or product-specific object path.
     * This runs only on host environment requests, outside MMIO/I2C paths. */
    if (!fuel || !supply) {
        error_setg(errp, "battery requires one CW221X fuel gauge and one SC89620 charger");
        return false;
    }
    *gauge = CW221X(fuel);
    *charger = SC89620(supply);
    return true;
}

static void best1700_get_charger_state(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Cw221xState *gauge;
    Sc89620State *charger;
    int64_t level;
    bool charging;

    if (!best1700_battery_devices(&gauge, &charger, errp)) {
        return;
    }
    level = gauge->capacity_pct;
    charging = charger->online;
    if (!visit_start_struct(v, name, NULL, 0, errp)) {
        return;
    }
    if (visit_type_int(v, "level", &level, errp) &&
        visit_type_bool(v, "charging", &charging, errp)) {
        visit_check_struct(v, errp);
    }
    visit_end_struct(v, NULL);
}

static void best1700_set_charger_state(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    Cw221xState *gauge;
    Sc89620State *charger;
    int64_t level;
    bool charging;
    bool valid;
    if (!visit_start_struct(v, name, NULL, 0, errp)) {
        return;
    }
    valid = visit_type_int(v, "level", &level, errp) &&
            visit_type_bool(v, "charging", &charging, errp) &&
            visit_check_struct(v, errp);
    visit_end_struct(v, NULL);
    if (!valid) {
        return;
    }
    if (level < 0 || level > 100) {
        error_setg(errp, "charger level must be an integer between 0 and 100");
        return;
    }
    if (!best1700_battery_devices(&gauge, &charger, errp)) {
        return;
    }
    /* BQL serializes the atomic environment update with guest I2C reads.
     * Keep guest control/profile registers and all other measurements intact.
     * The firmware samples the real SOC and VBUS/charge-state registers; no
     * guest battery cache, event or return value is changed here. */
    gauge->capacity_pct = level;
    charger->online = charging;
}

static uint64_t best1700_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1700MachineState *s = opaque;
    if (addr == 0x50 && size == sizeof(uint32_t)) {
        return ++s->aon_timer;
    }
    if (addr == 0x100 && size == sizeof(uint32_t)) {
        return 1;
    }
    /* AON status fields power up with clocks and reset deasserted. */
    return 1;
}

static void best1700_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size)
{
    Best1700MachineState *s = opaque;
    unsigned channel = (addr / 4) & 3;
    if (addr < 0x1000) {
        s->channels[channel].tx_count++;
        /* A doorbell moves one descriptor from the guest-facing vring and
         * delivers the matching completion interrupt to the peer endpoint. */
        s->channels[channel].rx_count++;
        s->channels[channel].ready = true;
        s->channels[channel].shutdown = false;
    }
}

static const MemoryRegionOps best1700_mmio_ops = {
    .read = best1700_mmio_read,
    .write = best1700_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t best1700_fast_ticks(Best1700Core *core)
{
    int64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                      core->fast_epoch_ns;
    return core->fast_ticks + muldiv64(MAX(elapsed, 0),
                                      BEST1700_FAST_TIMER_HZ,
                                      NANOSECONDS_PER_SECOND);
}

/* H87 (set by ours_cr_arm only when OURS_CHIP_RESET=1): SYSCTRL 0x8c bit 7 reads 1 while bit 5 is set. */
static bool ours_cr_sysctrl_8c;

static uint64_t best1700_sysctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1700Core *core = opaque;
    uint32_t value = core->sysctrl_regs[addr >> 2];
    if ((addr & ~3u) == 0x90 || (addr & ~3u) == 0x94) {
        if (core->hifi4) {
            value = (value & ~BEST1700_HIFI4_IRQ_MASK) |
                    best1700_hifi4_pending(core->hifi4);
        }
        if (core->m55_ipc) {
            value = (value & ~BEST1700_M55_IPC_IRQ_MASK) |
                    best1700_m55_ipc_pending(core->m55_ipc);
        }
    }
    if (addr >= 0xc0 && addr < 0xe0 && !(addr & 3) && size == 4) {
        unsigned index = (addr - 0xc0) / 4;
        return best1700_memsc_claim(core->sys_memsc, index);
    }
    if (addr == 0xe0 && size == 4) {
        return best1700_memsc_status(core->sys_memsc);
    }
    /* Both halves of the free-running counter use the virtual timebase,
     * including while the CPU sleeps between timer interrupts. */
    if ((addr & ~3u) == 0x288) {
        value = best1700_fast_ticks(core);
    } else if ((addr & ~3u) == 0x28c) {
        value = best1700_fast_ticks(core) >> 32;
    } else if ((addr & ~3u) == 0x8c && ours_cr_sysctrl_8c && (value & 0x20)) {
        /* Second-image boot (HARNESS ASSUMPTION H87, GUESS, not read from
         * hardware): bits 5/6 are taken to be a persistent boot mode that a
         * first boot image can leave for a second one, and bit 7 the status
         * bit the hardware sets once that mode is in effect, so bit 7 reads
         * 1 while bit 5 is set.  ours_cr_sysctrl_8c is set only by
         * ours_cr_arm (OURS_CHIP_RESET=1). */
        value |= 0x80;
    } else if ((addr & ~3u) == 0x1ac) {
        /* Display, GPU, DSP0 and PSRAM bus transactions are synchronous in
         * this model, so quiescence can be acknowledged immediately.
         * PSRAM1's request and acknowledgement use different bit positions. */
        value = core->sysctrl_regs[0x1a0 / 4] &
                ((1u << 3) | (1u << 5) | (1u << 7) |
                 (1u << 11) | (1u << 25));
        value |= (core->sysctrl_regs[0x1a0 / 4] & (1u << 26)) << 1;
    }
    if (core->sysctrl_reads++ < 128) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s SYSCTRL read offset=0x%04" HWADDR_PRIx
                      " value=0x%08x pc=0x%08x\n", core->name, addr, value,
                      core->cpu.cpu->env.regs[15]);
    }
    if (size == 1) {
        return (value >> ((addr & 3) * 8)) & 0xff;
    }
    if (size == 2) {
        return (value >> ((addr & 2) * 8)) & 0xffff;
    }
    return value;
}

static void best1700_sysctrl_write(void *opaque, hwaddr addr, uint64_t value,
                                    unsigned size)
{
    Best1700Core *core = opaque;
    uint32_t *reg = &core->sysctrl_regs[addr >> 2];
    unsigned shift = (addr & 3) * 8;
    uint32_t mask = size == 1 ? 0xffu : size == 2 ? 0xffffu : 0xffffffffu;
    if ((core->hifi4 || core->m55_ipc) &&
        ((addr & ~3u) == 0x90 || (addr & ~3u) == 0x94)) {
        uint32_t bits = ((uint32_t)value & mask) << shift;
        uint32_t owned = 0;

        if (core->hifi4) {
            owned |= BEST1700_HIFI4_IRQ_MASK;
            if ((addr & ~3u) == 0x90) {
                best1700_hifi4_set(core->hifi4, bits);
            } else {
                best1700_hifi4_clear(core->hifi4, bits);
            }
        }
        if (core->m55_ipc) {
            owned |= BEST1700_M55_IPC_IRQ_MASK;
            if ((addr & ~3u) == 0x90) {
                best1700_m55_ipc_set(core->m55_ipc, bits);
            } else {
                best1700_m55_ipc_clear(core->m55_ipc, bits);
            }
        }
        /* Preserve unrelated peer state without treating command bits as
         * storage. Each controller owns a disjoint set of latches. */
        if ((addr & ~3u) == 0x90) {
            core->sysctrl_regs[0x90 / 4] |= bits & ~owned;
        } else {
            core->sysctrl_regs[0x90 / 4] &= ~(bits & ~owned);
        }
        core->sysctrl_regs[0x94 / 4] = core->sysctrl_regs[0x90 / 4];
        return;
    }
    if (best1700_cmu_clock_write(core->sysctrl_regs,
                                G_N_ELEMENTS(core->sysctrl_regs),
                                BEST1700_CMU_SYS, addr, value, size)) {
        return;
    }
    if ((addr & ~3u) == 0x1ac) {
        return; /* FORCE_ACK is read-only status. */
    }
    if (addr >= 0xc0 && addr < 0xe0 && !(addr & 3) && size == 4) {
        best1700_memsc_release(core->sys_memsc, (addr - 0xc0) / 4,
                               value);
        return;
    }
    if (addr == 0xe0 && !(addr & 3) && size == 4) {
        /* SYS MEMSC_STATUS is read-only. */
        return;
    }
    *reg = (*reg & ~(mask << shift)) | ((uint32_t)value << shift);
    if ((addr & ~3u) == 0x5c) {
        unsigned divider = (*reg >> 21) & 3;
        uint32_t frequency = (*reg & (1u << 17)) ?
                             BEST1700_FAST_TIMER_HZ >> MIN(divider, 2u) :
                             BEST1700_SLOW_TIMER_HZ;
        best1700_aon_set_frequency(&core->sys_timer0, frequency);
    }
    if ((addr & ~3u) == 0x290 || (addr & ~3u) == 0x294) {
        uint64_t ticks = best1700_fast_ticks(core);
        core->fast_ticks = (addr & ~3u) == 0x290 ?
                          (ticks & 0xffffffff00000000ULL) | *reg :
                          ((uint64_t)*reg << 32) | (uint32_t)ticks;
        core->fast_epoch_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    if (core->sysctrl_writes++ < 128) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s SYSCTRL write offset=0x%04" HWADDR_PRIx
                      " value=0x%08" PRIx64 "\n", core->name, addr, value);
    }
}

static const MemoryRegionOps best1700_sysctrl_ops = {
    .read = best1700_sysctrl_read,
    .write = best1700_sysctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static bool best1700_dma_decode(void *core, hwaddr addr, unsigned *dma, hwaddr *offset)
{
    if (ours_dma2_on && core == ours_dma2_core &&
        addr >= ours_dma2_offset && addr < ours_dma2_offset + BEST1700_DMA_SIZE) {
        *dma = 2;
        *offset = addr - ours_dma2_offset;
        return true;
    }
    if (addr >= BEST1700_DMA0_OFFSET &&
        addr < BEST1700_DMA0_OFFSET + BEST1700_DMA_SIZE) {
        *dma = 0;
        *offset = addr - BEST1700_DMA0_OFFSET;
        return true;
    }
    if (addr >= BEST1700_DMA1_OFFSET &&
        addr < BEST1700_DMA1_OFFSET + BEST1700_DMA_SIZE) {
        *dma = 1;
        *offset = addr - BEST1700_DMA1_OFFSET;
        return true;
    }
    return false;
}

static uint32_t best1700_dma_merge(uint32_t old, hwaddr addr,
                                   uint64_t value, unsigned size)
{
    unsigned shift = (addr & 3) * 8;
    uint32_t mask = size == 1 ? 0xffu : size == 2 ? 0xffffu : 0xffffffffu;
    return (old & ~(mask << shift)) | (((uint32_t)value & mask) << shift);
}

static void best1700_dma_schedule(Best1700Core *core)
{
    if (!timer_pending(core->dma_timer)) {
        timer_mod(core->dma_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  BEST1700_DMA_TICK_NS);
    }
}

static void best1700_dma_refresh_irq(Best1700Core *core, unsigned dma)
{
    uint32_t *regs = DMA_REGS(core, dma);
    uint32_t tc = 0, err = 0;
    for (unsigned channel = 0; channel < BEST1700_DMA_CHANNELS; channel++) {
        uint32_t cfg = regs[(BEST1700_DMA_CH_BASE +
                             channel * BEST1700_DMA_CH_STRIDE +
                             BEST1700_DMA_CH_CFG) >> 2];
        if (cfg & (1u << 15)) {
            tc |= regs[BEST1700_DMA_RAW_TC_STATUS >> 2] & (1u << channel);
        }
        if (cfg & (1u << 14)) {
            err |= regs[BEST1700_DMA_RAW_ERR_STATUS >> 2] & (1u << channel);
        }
    }
    regs[BEST1700_DMA_INT_TC_STATUS >> 2] = tc;
    regs[BEST1700_DMA_INT_ERR_STATUS >> 2] = err;
    regs[BEST1700_DMA_INT_STATUS >> 2] = tc | err;
    if (dma == 2) {
        if (ours_dma2_irq) {
            qemu_set_irq(ours_dma2_irq, regs[BEST1700_DMA_INT_STATUS >> 2] != 0);
        }
        return;
    }
    if (dma >= G_N_ELEMENTS(core->dma_irq) || !core->dma_irq[dma]) {
        return;
    }
    if (DMA_REGS(core, dma)[BEST1700_DMA_INT_STATUS >> 2]) {
        qemu_irq_raise(core->dma_irq[dma]);
    } else {
        qemu_irq_lower(core->dma_irq[dma]);
    }
}

static void best1700_uart_dma_notify(void *opaque)
{
    Best1700Core *core = opaque;
    if (core->dma_pending[0] || core->dma_pending[1]) {
        best1700_dma_schedule(core);
    }
}

/* ours_nand rx-kick hook: the device has loaded RX bytes for the AP DMA. */
static void best1700_ap_nand_rx_kick(void *opaque)
{
    best1700_dma_schedule(opaque);
}

static Best1700Uart *best1700_dma_rx_source(Best1700Core *core, unsigned dma,
                                          unsigned channel)
{
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr base = BEST1700_DMA_CH_BASE + channel * BEST1700_DMA_CH_STRIDE;
    uint32_t cfg = regs[(base + BEST1700_DMA_CH_CFG) >> 2];
    unsigned request = (cfg >> 1) & 31;
    uint32_t source = regs[(base + BEST1700_DMA_CH_SRC) >> 2];

    /* System DMA0 request routing. Both the selector and fixed FIFO address
     * must match; unrelated endpoints must never consume UART input. */
    if (dma != 0 || core->real_bth || ((cfg >> 11) & 7) != 2) {
        return NULL;
    }
    if (!core->real_cp && request == 4 && source == BEST1700_UART0_BASE) {
        return &core->uart0;
    }
    if (request == 6 && source == BEST1700_UART1_BASE) {
        return &core->uart1;
    }
    if (core->real_cp && request == 8 && source == BEST1700_UART2_BASE) {
        return &core->uart2;
    }
    return NULL;
}

/* Flow 2 from the NAND controller's DMA port (AP, system DMA0, or DMA2 when OURS_DMA2=1). */
static bool best1700_dma_nand_rx(Best1700Core *core, unsigned dma,
                                 unsigned channel)
{
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr base = BEST1700_DMA_CH_BASE + channel * BEST1700_DMA_CH_STRIDE;
    uint32_t cfg = regs[(base + BEST1700_DMA_CH_CFG) >> 2];
    uint32_t source = regs[(base + BEST1700_DMA_CH_SRC) >> 2];

    return core->nand_rx_dma && (dma == 0 || dma == 2) && ((cfg >> 11) & 7) == 2 &&
           (source == BEST1700_NAND_DMA_PORT ||
            source == BEST1700_NAND_RX_FIFO);
}

/* Flow 1 into the NAND controller's DMA port (AP, system DMA0, or DMA2 when OURS_DMA2=1). */
static bool best1700_dma_nand_tx(Best1700Core *core, unsigned dma,
                                 unsigned channel)
{
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr base = BEST1700_DMA_CH_BASE + channel * BEST1700_DMA_CH_STRIDE;
    uint32_t cfg = regs[(base + BEST1700_DMA_CH_CFG) >> 2];
    uint32_t dest = regs[(base + BEST1700_DMA_CH_DST) >> 2];

    return core->nand_rx_dma && (dma == 0 || dma == 2) && ((cfg >> 11) & 7) == 1 &&
           dest == BEST1700_NAND_DMA_PORT;
}

/* The channel may run once the device holds every byte it will read. */
static bool best1700_dma_nand_rx_ready(Best1700Core *core, unsigned dma,
                                       unsigned channel)
{
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr base = BEST1700_DMA_CH_BASE + channel * BEST1700_DMA_CH_STRIDE;
    uint32_t control = regs[(base + BEST1700_DMA_CH_CONTROL) >> 2];

    return ours_nand_rx_pending() >=
           (control & 0xfffu) * (1u << ((control >> 18) & 7u));
}

/* Unequal widths: source beats are repacked little-endian into destination
 * units. Total bytes = count * src_width. A final partial destination unit
 * (total not a multiple of dst_width) is written with byte writes. */
static bool best1700_dma_transfer_repack(Best1700Core *core, unsigned dma,
                                         unsigned channel, MemTxAttrs attrs,
                                         bool nand_rx)
{
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr base = BEST1700_DMA_CH_BASE + channel * BEST1700_DMA_CH_STRIDE;
    hwaddr src = regs[(base + BEST1700_DMA_CH_SRC) >> 2];
    hwaddr dst = regs[(base + BEST1700_DMA_CH_DST) >> 2];
    uint32_t control = regs[(base + BEST1700_DMA_CH_CONTROL) >> 2];
    unsigned count = control & 0xfffu;
    unsigned src_width = 1u << ((control >> 18) & 7u);
    unsigned dst_width = 1u << ((control >> 21) & 7u);
    bool src_inc = (control & (1u << 26)) != 0;
    bool dst_inc = (control & (1u << 27)) != 0;
    uint8_t pack[8];
    unsigned fill = 0;
    hwaddr failed;

    for (unsigned i = 0; i < count; i++) {
        unsigned used = 0;

        failed = nand_rx ? BEST1700_NAND_RX_FIFO : src;
        if (address_space_read(&core->address_space, failed, attrs,
                               pack + fill, src_width) != MEMTX_OK) {
            goto bus_error;
        }
        fill += src_width;
        if (src_inc) {
            src += src_width;
        }
        while (fill - used >= dst_width) {
            failed = dst;
            if (address_space_write(&core->address_space, dst, attrs,
                                    pack + used, dst_width) != MEMTX_OK) {
                goto bus_error;
            }
            used += dst_width;
            if (dst_inc) {
                dst += dst_width;
            }
        }
        memmove(pack, pack + used, fill - used);
        fill -= used;
        regs[(base + BEST1700_DMA_CH_SRC) >> 2] = src;
        regs[(base + BEST1700_DMA_CH_DST) >> 2] = dst;
        regs[(base + BEST1700_DMA_CH_CONTROL) >> 2] =
            (control & ~0xfffu) | (count - i - 1);
    }
    for (unsigned i = 0; i < fill; i++) {
        failed = dst;
        if (address_space_write(&core->address_space, dst, attrs,
                                pack + i, 1) != MEMTX_OK) {
            goto bus_error;
        }
        if (dst_inc) {
            dst += 1;
        }
        regs[(base + BEST1700_DMA_CH_DST) >> 2] = dst;
    }
    return true;

bus_error:
    qemu_log_mask(LOG_GUEST_ERROR,
                  "best1700 %s DMA%u ch%u repack bus error addr=0x%08"
                  HWADDR_PRIx " widths=%u/%u\n",
                  core->name, dma, channel, failed, src_width, dst_width);
    return false;
}

static bool best1700_dma_transfer(Best1700Core *core, unsigned dma,
                                  unsigned channel)
{
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr base = BEST1700_DMA_CH_BASE +
                  channel * BEST1700_DMA_CH_STRIDE;
    hwaddr src = regs[(base + BEST1700_DMA_CH_SRC) >> 2];
    hwaddr dst = regs[(base + BEST1700_DMA_CH_DST) >> 2];
    uint32_t control = regs[(base + BEST1700_DMA_CH_CONTROL) >> 2];
    unsigned count = control & 0xfffu;
    unsigned src_width = 1u << ((control >> 18) & 7u);
    unsigned dst_width = 1u << ((control >> 21) & 7u);
    bool src_inc = (control & (1u << 26)) != 0;
    bool dst_inc = (control & (1u << 27)) != 0;
    Best1700Uart *rx_uart = best1700_dma_rx_source(core, dma, channel);
    bool nand_rx = best1700_dma_nand_rx(core, dma, channel);
    bool nand_port = nand_rx || best1700_dma_nand_tx(core, dma, channel);
    MemTxAttrs attrs = core->dma_sec ?
        best1700_sec_hdma_attrs(core->dma_sec, dma == 2 ? 0 : dma) : MEMTXATTRS_UNSPECIFIED;   /* H88 GUESS: DMA2 follows controller 0 */

    /* Unequal widths are repacked by best1700_dma_transfer_repack(), for the
     * NAND controller port only; every other channel keeps the old rule. The
     * supported widths are byte, halfword and word on both buses. */
    if (src_width > 4 || dst_width > 4 ||
        (src_width != dst_width && !nand_port) ||
        (rx_uart && src_inc) ||
        (src & (src_width - 1)) || (dst & (dst_width - 1))) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s DMA%u ch%u unsupported transfer "
                      "src=0x%08" HWADDR_PRIx " dst=0x%08" HWADDR_PRIx
                      " widths=%u/%u\n",
                      core->name, dma, channel, src, dst,
                      src_width, dst_width);
        return false;
    }
    if (src_width != dst_width) {
        return best1700_dma_transfer_repack(core, dma, channel, attrs,
                                            nand_rx);
    }

    for (unsigned i = 0; i < count; i++) {
        uint8_t payload[4] = { 0 };
        MemTxResult result;

        if (rx_uart && !best1700_uart_dma_rx_pending(rx_uart)) {
            /* Retain the live residual count until another physical byte
             * raises a request. An empty FIFO is not a zero-valued byte. */
            return true;
        }

        /* The device pops RX bytes at its RX FIFO register, not at the port. */
        result = address_space_read(&core->address_space,
                                    nand_rx ? BEST1700_NAND_RX_FIFO : src,
                                    attrs,
                                    payload, src_width);
        if (result != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "best1700 %s DMA%u ch%u read failed "
                          "src=0x%08" HWADDR_PRIx " bytes=%u\n",
                          core->name, dma, channel, src, src_width);
            return false;
        }
        result = address_space_write(&core->address_space, dst,
                                     attrs,
                                     payload, dst_width);
        if (result != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "best1700 %s DMA%u ch%u write failed "
                          "dst=0x%08" HWADDR_PRIx " bytes=%u\n",
                          core->name, dma, channel, dst, dst_width);
            return false;
        }
        if (src_inc) {
            src += src_width;
        }
        if (dst_inc) {
            dst += dst_width;
        }
        /* Preserve progress if a later beat encounters a bus error.  The
         * ISR uses these live addresses and residual count in its callback. */
        regs[(base + BEST1700_DMA_CH_SRC) >> 2] = src;
        regs[(base + BEST1700_DMA_CH_DST) >> 2] = dst;
        regs[(base + BEST1700_DMA_CH_CONTROL) >> 2] =
            (control & ~0xfffu) | (count - i - 1);
    }

    return true;
}

static bool best1700_dma_load_lli(Best1700Core *core, unsigned dma,
                                 unsigned channel, uint32_t lli)
{
    uint8_t descriptor[BEST1700_DMA_DESCRIPTOR_BYTES];
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr base = BEST1700_DMA_CH_BASE +
                  channel * BEST1700_DMA_CH_STRIDE;
    /* Bit zero selects an AHB master, not an address bit.  Both masters use
     * the same guest address space; the descriptor itself is word aligned. */
    hwaddr address = lli & ~1u;
    MemTxAttrs attrs = core->dma_sec ?
        best1700_sec_hdma_attrs(core->dma_sec, dma == 2 ? 0 : dma) : MEMTXATTRS_UNSPECIFIED;   /* H88 GUESS: DMA2 follows controller 0 */

    if ((address & 3) ||
        address > UINT32_MAX - (BEST1700_DMA_DESCRIPTOR_BYTES - 1) ||
        address_space_read(&core->address_space, address,
                           attrs, descriptor,
                           sizeof(descriptor)) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s DMA%u ch%u invalid LLI=0x%08x\n",
                      core->name, dma, channel, lli);
        return false;
    }
    regs[(base + BEST1700_DMA_CH_SRC) >> 2] = ldl_le_p(descriptor);
    regs[(base + BEST1700_DMA_CH_DST) >> 2] = ldl_le_p(descriptor + 4);
    regs[(base + BEST1700_DMA_CH_LLI) >> 2] = ldl_le_p(descriptor + 8);
    regs[(base + BEST1700_DMA_CH_CONTROL) >> 2] = ldl_le_p(descriptor + 12);
    return true;
}

static uint64_t best1700_dma_read(Best1700Core *core, hwaddr addr,
                                  unsigned size)
{
    unsigned dma;
    hwaddr offset;
    uint32_t value;

    if (!best1700_dma_decode(core, addr, &dma, &offset) ||
        offset >= BEST1700_DMA_REG_BYTES) {
        return 0;
    }
    value = DMA_REGS(core, dma)[offset >> 2];
    if (core->dma_reads++ < 1024) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s DMA%u read offset=0x%06" HWADDR_PRIx
                      " size=%u value=0x%08x pc=0x%08x\n",
                      core->name, dma, offset, size, value,
                      core->cpu.cpu->env.regs[15]);
    }
    if (size == 1) {
        return (value >> ((addr & 3) * 8)) & 0xff;
    }
    if (size == 2) {
        return (value >> ((addr & 2) * 8)) & 0xffff;
    }
    return value;
}

static void best1700_dma_complete(Best1700Core *core, unsigned dma,
                                  unsigned channel)
{
    uint32_t bit = 1u << channel;
    uint32_t *regs = DMA_REGS(core, dma);
    hwaddr ch_cfg = BEST1700_DMA_CH_BASE +
                    channel * BEST1700_DMA_CH_STRIDE + BEST1700_DMA_CH_CFG;
    hwaddr ctrl = ch_cfg - BEST1700_DMA_CH_CFG + BEST1700_DMA_CH_CONTROL;
    hwaddr lli_reg = ch_cfg - BEST1700_DMA_CH_CFG + BEST1700_DMA_CH_LLI;
    bool success = best1700_dma_transfer(core, dma, channel);

    if (success && (regs[ctrl >> 2] & 0xfff)) {
        DMA_PENDING(core, dma) |= bit;
        best1700_dma_refresh_irq(core, dma);
        return;
    }

    /* Terminal count belongs to the completed descriptor, even when a
     * following descriptor keeps the channel enabled.  Raw status remains
     * latched until the guest acknowledges it through the W1C register. */
    if (success) {
        uint32_t lli = regs[lli_reg >> 2];

        if (regs[ctrl >> 2] & (1u << 31)) {
            regs[BEST1700_DMA_RAW_TC_STATUS >> 2] |= bit;
        }
        if (lli & ~1u) {
            success = best1700_dma_load_lli(core, dma, channel, lli);
            if (success) {
                /* Execute the loaded descriptor on the next timer tick.
                 * Circular chains must never spin inside one callback. */
                DMA_PENDING(core, dma) |= bit;
                best1700_dma_refresh_irq(core, dma);
                return;
            }
        } else {
            regs[lli_reg >> 2] = 0;
        }
    }
    if (!success) {
        regs[BEST1700_DMA_RAW_ERR_STATUS >> 2] |= bit;
    }
    DMA_PENDING(core, dma) &= ~bit;
    regs[BEST1700_DMA_ENABLED_CHANNELS >> 2] &= ~bit;
    regs[ch_cfg >> 2] &= ~1u;
    best1700_dma_refresh_irq(core, dma);
}

static void best1700_dma_tick(void *opaque)
{
    Best1700Core *core = opaque;
    bool reschedule = false;

    for (unsigned dma = 0; dma < DMA_COUNT(core); dma++) {
        for (unsigned channel = 0; channel < BEST1700_DMA_CHANNELS; channel++) {
            uint32_t bit = 1u << channel;
            uint32_t cfg = DMA_REGS(core, dma)[(BEST1700_DMA_CH_BASE +
                           channel * BEST1700_DMA_CH_STRIDE +
                           BEST1700_DMA_CH_CFG) >> 2];
            unsigned flow = (cfg >> 11) & 7;
            if (!(DMA_PENDING(core, dma) & bit)) {
                continue;
            }
            if (!(cfg & 1)) {
                DMA_PENDING(core, dma) &= ~bit;
                continue;
            }
            if (!(DMA_REGS(core, dma)[BEST1700_DMA_CONFIG >> 2] & 1) ||
                (cfg & (1u << 18))) {
                continue;
            }
            /* The NAND RX FIFO is wired: it supplies the whole transfer at
             * once, so wait until the device holds all of it. */
            if (best1700_dma_nand_rx(core, dma, channel)) {
                if (!best1700_dma_nand_rx_ready(core, dma, channel)) {
                    continue;
                }
            } else if (flow == 2 || flow == 3 || flow == 4 ||
                       flow == 6 || flow == 7) {
                /* Only wired receive endpoints can supply physical
                 * requests. */
                Best1700Uart *uart = best1700_dma_rx_source(core, dma, channel);
                if (!uart || !best1700_uart_dma_rx_pending(uart)) {
                    continue;
                }
            }
            DMA_PENDING(core, dma) &= ~bit;
            best1700_dma_complete(core, dma, channel);
            if (DMA_PENDING(core, dma) & bit) {
                Best1700Uart *uart = best1700_dma_rx_source(core, dma, channel);
                reschedule |= !uart || best1700_uart_dma_rx_pending(uart);
            }
        }
    }
    if (reschedule) {
        best1700_dma_schedule(core);
    }
}

static void best1700_dma_write(Best1700Core *core, hwaddr addr,
                               uint64_t value, unsigned size)
{
    unsigned dma;
    hwaddr offset;
    uint32_t *regs;

    if (!best1700_dma_decode(core, addr, &dma, &offset) ||
        offset >= BEST1700_DMA_REG_BYTES) {
        return;
    }
    regs = DMA_REGS(core, dma);
    if (core->dma_writes++ < 1024) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s DMA%u write offset=0x%06" HWADDR_PRIx
                      " size=%u value=0x%08" PRIx64
                      " pc=0x%08x\n",
                      core->name, dma, offset, size, value,
                      core->cpu.cpu->env.regs[15]);
    }
    if (offset == BEST1700_DMA_INT_TC_CLEAR) {
        regs[BEST1700_DMA_RAW_TC_STATUS >> 2] &= ~((uint32_t)value);
        best1700_dma_refresh_irq(core, dma);
        return;
    }
    if (offset == BEST1700_DMA_INT_ERR_CLEAR) {
        regs[BEST1700_DMA_RAW_ERR_STATUS >> 2] &= ~((uint32_t)value);
        best1700_dma_refresh_irq(core, dma);
        return;
    }

    if (offset == BEST1700_DMA_ENABLED_CHANNELS ||
        offset == BEST1700_DMA_INT_STATUS ||
        offset == BEST1700_DMA_INT_TC_STATUS ||
        offset == BEST1700_DMA_INT_ERR_STATUS ||
        offset == BEST1700_DMA_RAW_TC_STATUS ||
        offset == BEST1700_DMA_RAW_ERR_STATUS) {
        /* These are controller status registers and are not writable. */
        return;
    }

    regs[offset >> 2] = best1700_dma_merge(regs[offset >> 2], addr,
                                            value, size);
    if (offset == BEST1700_DMA_CONFIG && (regs[offset >> 2] & 1)) {
        best1700_dma_schedule(core);
    }

    if (offset >= BEST1700_DMA_CH_BASE &&
        offset < BEST1700_DMA_CH_BASE +
                 BEST1700_DMA_CHANNELS * BEST1700_DMA_CH_STRIDE) {
        hwaddr rel = offset - BEST1700_DMA_CH_BASE;
        unsigned channel = rel / BEST1700_DMA_CH_STRIDE;
        unsigned reg = rel % BEST1700_DMA_CH_STRIDE;
        if (channel < BEST1700_DMA_CHANNELS &&
            (reg & ~3u) == BEST1700_DMA_CH_CFG &&
            (regs[offset >> 2] & 1)) {
            regs[BEST1700_DMA_ENABLED_CHANNELS >> 2] |= 1u << channel;
            DMA_PENDING(core, dma) |= 1u << channel;
            best1700_dma_schedule(core);
        } else if (channel < BEST1700_DMA_CHANNELS &&
                   (reg & ~3u) == BEST1700_DMA_CH_CFG) {
            regs[BEST1700_DMA_ENABLED_CHANNELS >> 2] &= ~(1u << channel);
            DMA_PENDING(core, dma) &= ~(1u << channel);
        }
        best1700_dma_refresh_irq(core, dma);
    }
}

static uint64_t best1700_sys_periph_read(void *opaque, hwaddr addr,
                                         unsigned size)
{
    Best1700Core *core = opaque;
    unsigned dma;
    hwaddr dma_offset;
    if (best1700_dma_decode(core, addr, &dma, &dma_offset)) {
        return best1700_dma_read(core, addr, size);
    }
    if (core->sys_periph_reads++ < 512) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s SYS_PERIPH read offset=0x%06" HWADDR_PRIx
                      " size=%u pc=0x%08x\n", core->name, addr, size,
                      core->cpu.cpu->env.regs[15]);
    }
    return 0;
}

static void best1700_sys_periph_write(void *opaque, hwaddr addr,
                                      uint64_t value, unsigned size)
{
    Best1700Core *core = opaque;
    unsigned dma;
    hwaddr dma_offset;
    if (best1700_dma_decode(core, addr, &dma, &dma_offset)) {
        best1700_dma_write(core, addr, value, size);
        return;
    }
    if (core->sys_periph_writes++ < 512) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 %s SYS_PERIPH write offset=0x%06" HWADDR_PRIx
                      " size=%u value=0x%08" PRIx64 " pc=0x%08x\n",
                      core->name, addr, size, value,
                      core->cpu.cpu->env.regs[15]);
    }
}

static const MemoryRegionOps best1700_sys_periph_ops = {
    .read = best1700_sys_periph_read,
    .write = best1700_sys_periph_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t best1700_ispi_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    Best1700MachineState *s = opaque;
    uint64_t result = 0;
    best1700_ispi_read(&s->ispi, addr, size, &result);
    return result;
}

static void best1700_ispi_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                                     unsigned size)
{
    Best1700MachineState *s = opaque;
    best1700_ispi_write(&s->ispi, addr, size, value);
}

static const MemoryRegionOps best1700_ispi_ops = {
    .read = best1700_ispi_mmio_read,
    .write = best1700_ispi_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void best1700_write_vectors(Best1700Core *core)
{
    uint32_t *vectors = memory_region_get_ram_ptr(&core->vectors);
    vectors[0] = core->boot_sp;
    vectors[1] = core->boot_pc;
    /* Boot configuration word consumed by the early clock-mode query. */
    *(uint16_t *)((uint8_t *)vectors + 0x2c) = 1;
}

static void best1700_stub_code(Best1700Core *core)
{
    uint8_t *ram = memory_region_get_ram_ptr(&core->ram);
    /* WFI; B . (Thumb), enough to keep a synthetic endpoint alive. */
    ram[0x100] = 0x30;
    ram[0x101] = 0xbf;
    ram[0x102] = 0xfe;
    ram[0x103] = 0xe7;
}

static void best1700_nonsecure_handoff(Best1700Core *core)
{
    if (core->secure_boot || core->real_bth || core->real_cp || core->real_btc) {
        /* Real reset starts in Secure state. Only the legacy application
         * entry bypasses a boot stage below. Peer firmware initializes its
         * own exception state; it has no AP TEE-to-NS handoff. */
        return;
    }

    /* The compatibility handoff starts application images in the nonsecure
     * view. Secure boot instead lets the TEE initialize and enter the AP. */
    if (arm_feature(&core->cpu.cpu->env, ARM_FEATURE_M_SECURITY)) {
        /* The application images use the non-secure memory view.  The board
         * does not expose a secure-only aperture to these cores, so model one
         * enabled SAU region covering the guest address space. */
        core->cpu.cpu->env.sau.rnr = 0;
        core->cpu.cpu->env.sau.rbar[0] = 0;
        core->cpu.cpu->env.sau.rlar[0] = 0xfffff000u | 1u;
        core->cpu.cpu->env.sau.ctrl = 1;
        /* Firmware uses the M55 floating-point context from the application
         * world; grant CP10/CP11 access in both banks for deterministic boot. */
        core->cpu.cpu->env.v7m.cpacr[M_REG_NS] = 0x00f00000u;
        core->cpu.cpu->env.v7m.cpacr[M_REG_S] = 0x00f00000u;
        core->cpu.cpu->env.v7m.nsacr = 0x00000c00u;
        /* This direct application handoff also assigns external interrupts
         * to the non-secure world.  Otherwise its NVIC enable writes are
         * ignored and a pending peripheral IRQ cannot wake WFI. */
        for (unsigned irq = NVIC_INTERNAL_VECTORS;
             irq < core->cpu.nvic.num_irq; irq++) {
            core->cpu.nvic.itns[irq] = true;
        }
        core->cpu.cpu->env.v7m.secure = false;
        arm_rebuild_hflags(&core->cpu.cpu->env);
    }
}

static void best1700_core_reset(void *opaque)
{
    Best1700Core *core = opaque;

    if (core->real_bth || core->real_cp || core->real_btc) {
        /* This callback runs during machine reset, when CPUs are stopped.
         * Guest reset commands take the asynchronous path below. */
        core->peer_reset_generation++;
        core->peer_running = false;
        core->peer_reset_pending = false;
        core->peer_held = true;
        core->peer_needs_reset = true;
        core->peer_waiting = false;
        core->cpu.cpu->power_state = PSCI_OFF;
        CPU(core->cpu.cpu)->halted = 1;
        return;
    }
    best1700_nonsecure_handoff(core);
}

typedef struct Best1700PeerResetWork {
    Best1700Core *core;
    uint64_t generation;
    uint32_t vtor;
    bool asserted;
    bool reset_cpu;
} Best1700PeerResetWork;

static void best1700_peer_reset_work(CPUState *cpu, run_on_cpu_data data)
{
    g_autofree Best1700PeerResetWork *work = data.host_ptr;
    Best1700Core *core = work->core;

    if (work->generation != core->peer_reset_generation) {
        return;
    }
    /* Execute reset in the target CPU context, as ARM's power-control code
     * does. In particular, never reset a running peer from an AP MMIO call. */
    if (work->reset_cpu) {
        core->cpu.cpu->init_svtor = work->vtor & ~127u;
        core->cpu.cpu->init_nsvtor = work->vtor & ~127u;
        cpu_reset(cpu);
        device_cold_reset(DEVICE(&core->cpu.nvic));
        best1700_nonsecure_handoff(core);
        core->peer_needs_reset = false;
        if (core->peer_reset_done) {
            core->peer_reset_done(core->peer_reset_opaque);
        }
    }
    if (work->asserted) {
        core->cpu.cpu->power_state = PSCI_OFF;
        cpu->halted = 1;
        cpu->exception_index = EXCP_HLT;
    } else {
        core->cpu.cpu->power_state = PSCI_ON;
        cpu->halted = 0;
        if (cpu->exception_index == EXCP_HLT) {
            cpu->exception_index = -1;
        }
    }
    core->peer_running = !work->asserted;
    core->peer_reset_pending = false;
}

static void best1700_peer_schedule(Best1700Core *core, bool asserted,
                                    bool reset_cpu, uint32_t vtor)
{
    Best1700PeerResetWork *work = g_new0(Best1700PeerResetWork, 1);

    core->peer_held = asserted;
    core->peer_reset_pending = true;
    work->core = core;
    work->generation = ++core->peer_reset_generation;
    work->vtor = vtor;
    work->asserted = asserted;
    work->reset_cpu = reset_cpu;
    async_run_on_cpu(CPU(core->cpu.cpu), best1700_peer_reset_work,
                      RUN_ON_CPU_HOST_PTR(work));
}

static void best1700_bth_update_control(Best1700MachineState *s)
{
    Best1700Core *core = &s->core[2];
    bool reset = s->bth_cmu_reset ||
                 best1700_bth_power_is_off(&s->bth_power) ||
                 best1700_bth_power_is_reset_asserted(&s->bth_power);
    bool held = reset || best1700_bth_power_is_clock_stopped(&s->bth_power);

    /* Keep the need for a reset latched until target-CPU work completes.
     * A retained wake may overtake the queued power-down work under MTTCG. */
    if (reset) {
        core->peer_needs_reset = true;
    }
    if (core->ready && (held != core->peer_held ||
                       (!held && core->peer_needs_reset))) {
        best1700_peer_schedule(core, held,
            !held && core->peer_needs_reset, s->bth.vtor[0]);
    }
}

static void best1700_bth_set_reset(void *opaque, bool asserted, uint32_t vtor)
{
    Best1700MachineState *s = opaque;

    /* The callback also covers CMU reset pulses without changing its latch. */
    s->bth_cmu_reset = asserted;
    best1700_bth_update_control(s);
}

static void best1700_bth_lpu_completed(void *opaque, bool awake)
{
    Best1700MachineState *s = opaque;

    /* This is the automatic sequencer's completed oscillator wake, not
     * cold/manual power availability. No PLL lock is fabricated. */
    best1700_bth_timing_set_lpu_clock_status(&s->bth_timing, awake, false);
}

static void best1700_bth_power_changed(void *opaque, bool off,
                                      bool reset, bool clock_stopped)
{
    Best1700MachineState *s = opaque;

    best1700_bth_update_control(s);
}

static void best1700_bth_refresh_wake(Best1700MachineState *s)
{
    /* Timer20/21 are the two channels of the BTH always-on timer2.
     * Other established peripheral routes pass through the CMU wake masks. */
    uint32_t sources = (s->bth_wake_aggregate ? (1u << 16) : 0) |
                       (s->bth_irq_level[19] ? (1u << 5) : 0) |
                       (s->bth_irq_level[20] ? (1u << 6) : 0);

    best1700_bth_power_set_wake(&s->bth_power, sources);
}

static void best1700_bth_wake_changed(void *opaque, bool level)
{
    Best1700MachineState *s = opaque;

    s->bth_wake_aggregate = level;
    best1700_bth_refresh_wake(s);
}

static void best1700_bth_irq_input(void *opaque, int irq, int level)
{
    Best1700MachineState *s = opaque;

    g_assert(irq >= 0 && irq < G_N_ELEMENTS(s->bth_irq_level));
    s->bth_irq_level[irq] = level != 0;
    best1700_bth_timing_set_irq_level(&s->bth_timing, irq, level != 0);
    best1700_bth_refresh_wake(s);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->core[2].cpu), irq), level);
}

static void best1700_bth_cpu_reset_done(void *opaque)
{
    Best1700MachineState *s = opaque;

    /* NVIC reset loses its input levels, not the peripheral requests in the
     * retained domain. Re-drive all connected sources without ACK side effects. */
    for (unsigned irq = 0; irq < G_N_ELEMENTS(s->bth_irq_level); irq++) {
        qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->core[2].cpu), irq),
                     s->bth_irq_level[irq]);
    }
}

static void best1700_cp_set_control(void *opaque, bool reset_asserted,
                                     bool waiting, uint32_t vtor)
{
    Best1700Core *core = opaque;
    bool held = reset_asserted || waiting;

    if (reset_asserted) {
        core->peer_needs_reset = true;
    }
    core->peer_waiting = waiting;
    /* CORE_WAIT can hold a live processor without destroying its context.
     * Initial reset vectors are fetched only when both controls release. */
    best1700_peer_schedule(core, held, !held && core->peer_needs_reset, vtor);
}

static void best1700_load_image(Best1700Core *core, const char *path, const char *role)
{
    gsize size;
    g_autofree gchar *data = NULL;
    g_autoptr(GError) error = NULL;
    uint8_t *flash;

    if (!path || !*path) {
        return;
    }
    if (!g_file_get_contents(path, &data, &size, &error)) {
        error_setg(&error_fatal, "cannot load BEST1700 %s image %s: %s",
                   core->name, path, error->message);
        return;
    }
    if (size > BEST1700_FLASH_SIZE) {
        error_setg(&error_fatal, "BEST1700 %s image is larger than its flash window",
                   core->name);
        return;
    }
    s4_note_image(role, data, size);   /* S5: digest of the bytes as loaded */
    flash = memory_region_get_ram_ptr(&core->flash);
    memcpy(flash, data, size);
    core->image_loaded = true;
}

static void best1700_seed_boot_rom(Best1700Core *core)
{
    uint8_t *flash = memory_region_get_ram_ptr(&core->flash);
    uint32_t start = core->code_offset > core->boot_rom_size ?
                     core->code_offset - core->boot_rom_size : 0;

    /* The application calls a small immutable boot ROM window immediately
     * before its flash slot.  Return stubs keep those calls deterministic
     * until the individual ROM services are modelled. */
    for (uint32_t off = start; off + 1 < core->code_offset; off += 2) {
        flash[off] = 0x70;
        flash[off + 1] = 0x47;
    }
}

static void best1700_load_secure_image(Best1700MachineState *s,
                                       Best1700Core *core)
{
    g_autofree gchar *data = NULL;
    g_autoptr(GError) error = NULL;
    gsize size;
    uint64_t address = (uint64_t)s->image_flash_base[3] + s->image_code_offset[3];
    uint64_t offset;

    if ((!s->tee_image || !*s->tee_image) && s->nor_image && *s->nor_image) {
        /* the entry shim is part of the NOR image (the image builder writes it there); its place is
         * checked against the boot vector only */
        if (address < core->flash_base || core->boot_pc < address ||
            (uint64_t)core->boot_pc - core->flash_base >= core->code_offset) {
            error_report("secure boot entry lies outside the flash slot below the application image");
            exit(1);
        }
        return;
    }
    if (!s->tee_image || !*s->tee_image ||
        !g_file_get_contents(s->tee_image, &data, &size, &error)) {
        error_report("secure-boot requires a readable tee-image: %s",
                      error ? error->message : "no image supplied");
        exit(1);
    }
    if (address < core->flash_base) {
        error_report("TEE image starts before the AP flash window");
        exit(1);
    }
    s4_note_image("tee-image", data, size);   /* S5: digest of the bytes as loaded */
    offset = address - core->flash_base;
    if (offset >= core->code_offset || size > core->code_offset - offset ||
        core->boot_pc < address || (uint64_t)core->boot_pc >= address + size) {
        error_report("TEE image or secure boot entry lies outside its flash slot");
        exit(1);
    }
    memcpy((uint8_t *)memory_region_get_ram_ptr(&core->flash) + offset, data, size);
}

static MemoryRegion *best1700_mpc_map(Best1700Core *core,
                                      Best1700MpcState *mpc,
                                      MemoryRegion *storage, hwaddr registers)
{
    SysBusDevice *device = SYS_BUS_DEVICE(mpc);

    object_property_set_link(OBJECT(mpc), "downstream", OBJECT(storage),
                              &error_fatal);
    sysbus_realize(device, &error_fatal);
    memory_region_add_subregion_overlap(&core->space, registers,
        sysbus_mmio_get_region(device, 0), 2);
    return sysbus_mmio_get_region(device, 1);
}

static void best1700_map_memory(Best1700MachineState *s, Best1700Core *core)
{
    MemoryRegion *flash_view = &core->flash;
    MemoryRegion *psram_view = &core->psram;
    char name[64];

    /* Realize after the M55 chooses the target page size, before loading any
     * image. MPC geometry follows that page size; guest code reads BLK_CFG.
     * The legacy direct NS boot path retains its existing unfiltered map. */
    if (core->secure_boot) {
        object_initialize_child(OBJECT(s), "flash-mpc", &s->flash_mpc,
                                  TYPE_BEST1700_MPC);
        object_initialize_child(OBJECT(s), "psram-mpc", &s->psram_mpc,
                                  TYPE_BEST1700_MPC);
        flash_view = best1700_mpc_map(core, &s->flash_mpc, &core->flash,
                                       BEST1700_FLASH_MPC_BASE);
        psram_view = best1700_mpc_map(core, &s->psram_mpc, &core->psram,
                                       BEST1700_PSRAM_MPC_BASE);
    }
    if (core->real_cp) {
        if (s->secure_boot) {
            psram_view = best1700_master_gate_init(&s->cp_psram_gate, OBJECT(s),
                "best1700.cp.psram-master", &s->sec,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->psram_mpc), 1));
        } else {
            memory_region_init_alias(&s->cp_psram_view, OBJECT(s),
                "best1700.cp.psram-shared", &s->core[0].space,
                BEST1700_PSRAM_BASE, BEST1700_PSRAM_SIZE);
            psram_view = &s->cp_psram_view;
        }
    }
    if (core == &s->core[0] &&
        (core->secure_boot || s->bth_real_boot || s->cp_real_boot)) {
        for (unsigned i = 0; i < BEST1700_SYS_SRAM_BANKS; i++) {
            g_snprintf(name, sizeof(name), "best1700.sram%u", i);
            memory_region_init_ram(&s->sram_storage[i], NULL, name,
                                     BEST1700_SYS_SRAM_BANK_SIZE, &error_fatal);
        }
        if (s->bth_real_boot) {
            best1700_bth_bind_storage(&s->bth, OBJECT(s),
                                       &s->sram_storage[6], &s->sram_storage[7]);
        }
        for (unsigned i = 0; i < BEST1700_SYS_SRAM_BANKS; i++) {
            MemoryRegion *view = s->bth_real_boot && i >= 6 ?
                &s->bth.sys_ram[i - 6] : &s->sram_storage[i];

            if (core->secure_boot) {
                g_snprintf(name, sizeof(name), "sram-mpc[%u]", i);
                object_initialize_child(OBJECT(s), name, &s->sram_mpc[i],
                                          TYPE_BEST1700_MPC);
                view = best1700_mpc_map(core, &s->sram_mpc[i], view,
                    BEST1700_SRAM_MPC_BASE + i * BEST1700_SRAM_MPC_STRIDE);
            }
            memory_region_add_subregion(&core->space,
                BEST1700_SYS_SRAM_BASE + i * BEST1700_SYS_SRAM_BANK_SIZE, view);
            g_snprintf(name, sizeof(name), "best1700.sram%u-data", i);
            memory_region_init_alias(&s->sram_data[i], OBJECT(s), name,
                                      view, 0, BEST1700_SYS_SRAM_BANK_SIZE);
            /* Only the eight explicit SYS_SRAM banks override the generic
             * RAM scaffold. TCM core/AXI views remain behind their TGU. */
            memory_region_add_subregion_overlap(&core->space,
                BEST1700_SYS_SRAM_DATA_BASE + i * BEST1700_SYS_SRAM_BANK_SIZE,
                &s->sram_data[i], 2);
        }
    }

    if (s->bth_real_boot) {
        static const hwaddr bth_ram_base[] = {
            BEST1700_BTH_RAM_BASE, BEST1700_BTH_RAMX_BASE,
        };
        for (unsigned i = 0; i < G_N_ELEMENTS(bth_ram_base); i++) {
            g_snprintf(name, sizeof(name), "best1700.%s.bth-ram%u", core->name, i);
            memory_region_init_alias(&core->bth_ram[i], OBJECT(s), name,
                                      &s->bth.ram, 0, BEST1700_BTH_RAM_SIZE);
            memory_region_add_subregion_overlap(&core->space, bth_ram_base[i],
                                                 &core->bth_ram[i], 2);
        }
        if (core != &s->core[0]) {
            for (unsigned i = 0; i < 4; i++) {
                hwaddr base = 0x02600000u + (i % 2) * 0x100000u +
                    (i / 2) * 0x20000000u;

                g_snprintf(name, sizeof(name), "best1700.%s.sys-shared%u", core->name, i);
                memory_region_init_alias(&core->shared_sys_ram[i], OBJECT(s),
                    name, &s->bth.sys_ram[i % 2], 0, 0x100000);
                memory_region_add_subregion_overlap(&core->space, base,
                    &core->shared_sys_ram[i], 2);
            }
        }
        Best1700AonEndpoint endpoint = best1700_bth_endpoint(&s->bth);
        best1700_aon_connect_endpoint(&core->aon_cmu, &endpoint);
        for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_cache); i++) {
            g_snprintf(name, sizeof(name), "best1700.%s.bth-cache%u", core->name, i);
            memory_region_init_alias(&core->bth_cache[i], OBJECT(s), name,
                &s->bth_cache[i].region, 0, BEST1700_CACHE_REG_SIZE);
            memory_region_add_subregion(&core->space,
                0x0338a000 + i * 0x100000, &core->bth_cache[i]);
        }
        static const hwaddr bth_timer_base[] = {
            0x4008b000, 0x50002000, 0x50003000,
        };
        g_snprintf(name, sizeof(name), "best1700.%s.bth-timing-cmu", core->name);
        memory_region_init_alias(&core->bth_timing_cmu, OBJECT(s), name,
            &s->bth_timing.cmu, 0, BEST1700_BTH_TIMING_WINDOW);
        memory_region_add_subregion_overlap(&core->space, 0x50000000,
                                              &core->bth_timing_cmu, 4);
        g_snprintf(name, sizeof(name), "best1700.%s.bth-memsc-cmu", core->name);
        memory_region_init_alias(&core->bth_memsc_cmu, OBJECT(s), name,
            &s->bth_memsc.cmu, 0, BEST1700_BTH_MEMSC_WINDOW);
        memory_region_add_subregion_overlap(&core->space, 0x50000000,
                                              &core->bth_memsc_cmu, 4);
        for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_spi); i++) {
            g_snprintf(name, sizeof(name), "best1700.%s.bth-spi%u", core->name, i);
            memory_region_init_alias(&core->bth_spi[i], OBJECT(s), name,
                &s->bth_spi[i].iomem, 0, BEST1700_SPI_WINDOW);
            memory_region_add_subregion_overlap(&core->space,
                0x50010000 + i * 0x1000, &core->bth_spi[i], 2);
        }
        for (unsigned i = 0; i < BEST1700_BTH_TIMING_COUNT; i++) {
            g_snprintf(name, sizeof(name), "best1700.%s.bth-timer%u", core->name, i);
            memory_region_init_alias(&core->bth_timers[i], OBJECT(s), name,
                &s->bth_timing.timers[i].region, 0, BEST1700_BTH_TIMING_WINDOW);
            memory_region_add_subregion_overlap(&core->space, bth_timer_base[i],
                                                  &core->bth_timers[i], 3);
        }
    }

    memory_region_add_subregion(&core->space, core->flash_base, flash_view);
    g_snprintf(name, sizeof(name), "best1700.%s.flash-nc", core->name);
    memory_region_init_alias(&core->flash_nc, OBJECT(s), name, flash_view,
                              0, BEST1700_FLASH_SIZE);
    memory_region_add_subregion(&core->space,
                                core == &s->core[2] ?
                                BEST1700_BTH_FLASH_NC_BASE :
                                core->flash_base + 0x20000000u,
                                &core->flash_nc);
    g_snprintf(name, sizeof(name), "best1700.%s.flash-x", core->name);
    memory_region_init_alias(&core->flash_x, OBJECT(s), name, flash_view,
                              0, BEST1700_FLASH_SIZE);
    memory_region_add_subregion(&core->space, 0x08000000, &core->flash_x);
    if (core == &s->core[2]) {
        memory_region_init_alias(&core->bth_flash_x, OBJECT(s),
                                  "best1700.bth.flash-x-cached", flash_view,
                                  0, BEST1700_FLASH_SIZE);
        memory_region_add_subregion(&core->space, BEST1700_BTH_FLASHX_BASE,
                                    &core->bth_flash_x);
    }

    memory_region_add_subregion(&core->space, BEST1700_PSRAM_BASE, psram_view);
    g_snprintf(name, sizeof(name), "best1700.%s.psram-nc", core->name);
    memory_region_init_alias(&core->psram_nc, OBJECT(s), name, psram_view,
                              0, BEST1700_PSRAM_SIZE);
    memory_region_add_subregion(&core->space, 0x38000000, &core->psram_nc);
}

static void best1700_init_core(Best1700MachineState *s, unsigned index,
                               const char *name, uint32_t flash_base,
                               uint32_t code_offset, uint32_t boot_sp,
                               uint32_t boot_pc, bool execute)
{
    Best1700Core *core = &s->core[index];
    DeviceState *device;
    char region_name[64];
    core->name = name;
    core->flash_base = flash_base;
    core->code_offset = code_offset;
    core->boot_rom_size = s->boot_rom_size;
    core->boot_sp = boot_sp;
    core->boot_pc = boot_pc;
    core->sys_memsc = &s->sys_memsc;
    core->secure_boot = execute && s->secure_boot;
    /* AP system HDMA transactions use the AON master policy, independently
     * of the CPU's current Secure/Nonsecure execution state. Peer-local
     * DMA security routing is not established by this AP integration. */
    core->dma_sec = core->secure_boot ? &s->sec : NULL;
    core->real_bth = index == 2 && s->bth_real_boot;
    core->real_cp = index == 1 && s->cp_real_boot;
    memory_region_init(&core->space, OBJECT(s), name, UINT64_MAX);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.flash", name);
    memory_region_init_rom(&core->flash, NULL, region_name,
                           BEST1700_FLASH_SIZE, &error_fatal);
    memset(memory_region_get_ram_ptr(&core->flash), 0xff, BEST1700_FLASH_SIZE);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.flash-storage", name);
    address_space_init(&core->flash_storage_as, &core->flash, region_name);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.ram", name);
    memory_region_init_ram(&core->ram, NULL, region_name,
                           BEST1700_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(&core->space, BEST1700_RAM_BASE, &core->ram);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.psram", name);
    memory_region_init_ram(&core->psram, NULL, region_name,
                           BEST1700_PSRAM_SIZE, &error_fatal);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.low-ram", name);
    memory_region_init_ram(&core->low_ram, NULL, region_name,
                           BEST1700_LOW_RAM_SIZE, &error_fatal);
    memory_region_add_subregion(&core->space, BEST1700_LOW_RAM_BASE,
                                &core->low_ram);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.sysctrl", name);
    memory_region_init_io(&core->sysctrl, NULL, &best1700_sysctrl_ops, core,
                          region_name, BEST1700_SYSCTRL_SIZE);
    memory_region_add_subregion(&core->space, BEST1700_SYSCTRL_BASE,
                                &core->sysctrl);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.sys-periph", name);
    memory_region_init_io(&core->sys_periph, NULL, &best1700_sys_periph_ops,
                          core, region_name, BEST1700_SYS_PERIPH_SIZE);
    memory_region_add_subregion_overlap(&core->space, BEST1700_SYS_PERIPH_BASE,
                                        &core->sys_periph, -2);
    /* Early boot code in some BEST1700 images uses the legacy 0x400aXXXX
     * aliases while later drivers use the documented 0x401aXXXX windows.
     * Keep both views backed by the same DMA state. */
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.dma0-alias",
               name);
    memory_region_init_alias(&core->dma0_alias, NULL, region_name,
                             &core->sys_periph, BEST1700_DMA0_OFFSET,
                             BEST1700_DMA_SIZE);
    memory_region_add_subregion_overlap(&core->space,
                                        BEST1700_DMA0_ALIAS_BASE,
                                        &core->dma0_alias, -1);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.dma1-alias",
               name);
    memory_region_init_alias(&core->dma1_alias, NULL, region_name,
                             &core->sys_periph, BEST1700_DMA1_OFFSET,
                             BEST1700_DMA_SIZE);
    memory_region_add_subregion_overlap(&core->space,
                                        BEST1700_DMA1_ALIAS_BASE,
                                        &core->dma1_alias, -1);
    /* The AP configures the BTH subsystem during early boot.  Keep this
     * window separate from the AP system-peripheral bank so it can later be
     * replaced by clock, timer, and sensor IP models without changing the
     * machine or board profile. */
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.bth-periph",
               name);
    best1700_apb_window_init(&core->bth_periph, OBJECT(s), region_name,
                             BEST1700_BTH_PERIPH_SIZE, NULL);
    best1700_apb_window_add(&core->bth_periph, &core->space,
                            BEST1700_BTH_PERIPH_BASE, -1);
    /* UART0/1 live inside the generic system-control aperture and need a
     * higher-priority IP window.  UART2 is a separate 0x40011000 window. */
    best1700_uart_init(&core->uart0, OBJECT(s), "uart0",
                       BEST1700_UART_SIZE, NULL);
    best1700_uart_init(&core->uart1, OBJECT(s), "uart1",
                       BEST1700_UART_SIZE, NULL);
    best1700_uart_init(&core->uart2, OBJECT(s), "uart2",
                       BEST1700_UART_SIZE, NULL);
    /* UART timing starts on the 26 MHz crystal source. */
    best1700_uart_set_clock(&core->uart0, 26000000);
    best1700_uart_set_clock(&core->uart1, 26000000);
    best1700_uart_set_clock(&core->uart2, 26000000);
    best1700_uart_add(&core->uart0, &core->space,
        core->real_bth ? 0x5000b000 : BEST1700_UART0_BASE, 1);
    best1700_uart_add(&core->uart1, &core->space,
        core->real_bth ? 0x5000c000 : BEST1700_UART1_BASE, 1);
    best1700_uart_add(&core->uart2, &core->space,
        core->real_bth ? 0x50071000 : BEST1700_UART2_BASE, 1);
    if (index == 0) {
        best1700_uart_set_chardev(&core->uart0, serial_hd(0));
        best1700_uart_set_chardev(&core->uart1, serial_hd(1));
        best1700_uart_set_chardev(&core->uart2, serial_hd(2));
        best1700_uart_console_attach(&core->uart0);   /* H75: AP console harness, off unless OURS_UART0_* is set */
    } else if (core->real_bth) {
        best1700_uart_set_chardev(&core->uart0, serial_hd(3));
    }
    /* 0x40080000 is the always-on clock-management aperture.  Keep it
     * separate from the synthetic IPC doorbell window: the latter is placed
     * at a high private address so firmware CMU accesses cannot be consumed
     * as RPMsg notifications. */
    best1700_aon_init(&core->aon_cmu, OBJECT(s), "aon-cmu",
                      BEST1700_AON_CMU, BEST1700_AON_WINDOW_SIZE, NULL);
    best1700_aon_init(&core->aon_wdt, OBJECT(s), "aon-wdt",
                      BEST1700_AON_WDT, BEST1700_AON_WINDOW_SIZE, NULL);
    best1700_aon_init(&core->aon_timer0, OBJECT(s), "aon-timer0",
                      BEST1700_AON_TIMER, BEST1700_AON_WINDOW_SIZE, NULL);
    best1700_aon_init(&core->aon_timer1, OBJECT(s), "aon-timer1",
                      BEST1700_AON_TIMER, BEST1700_AON_WINDOW_SIZE, NULL);
    best1700_aon_init(&core->sys_timer0, OBJECT(s), "sys-timer0",
                      BEST1700_AON_TIMER, BEST1700_AON_WINDOW_SIZE, NULL);
    best1700_aon_set_frequency(&core->aon_cmu, BEST1700_SLOW_TIMER_HZ);
    best1700_aon_set_frequency(&core->aon_timer0, BEST1700_SLOW_TIMER_HZ);
    best1700_aon_set_frequency(&core->aon_timer1, BEST1700_SLOW_TIMER_HZ);
    best1700_aon_set_frequency(&core->sys_timer0, BEST1700_SLOW_TIMER_HZ);
    best1700_aon_init(&core->aon_psc, OBJECT(s), "aon-psc",
                      BEST1700_AON_GENERIC, BEST1700_AON_WINDOW_SIZE, NULL);
    best1700_aon_init(&core->aon_generic, OBJECT(s), "aon-generic",
                      BEST1700_AON_GENERIC, BEST1700_AON_GENERIC_SIZE, NULL);
    best1700_aon_set_memsc(&core->aon_cmu, &s->aon_memsc);
    best1700_aon_add(&core->aon_cmu, &core->space, BEST1700_AON_CMU_BASE, 2);
    best1700_aon_add(&core->aon_wdt, &core->space, BEST1700_AON_WDT_BASE, 2);
    best1700_aon_add(&core->aon_timer0, &core->space,
                     BEST1700_AON_TIMER0_BASE, 2);
    best1700_aon_add(&core->aon_timer1, &core->space,
                     BEST1700_AON_TIMER1_BASE, 2);
    best1700_aon_add(&core->sys_timer0, &core->space,
                     BEST1700_SYS_TIMER0_BASE, 2);
    best1700_aon_add(&core->aon_psc, &core->space,
                     BEST1700_AON_PSC_BASE, 2);
    /* GPIO/IOMUX/PMU and the remaining AON blocks share a sparse 0x4008xxxx
     * aperture.  Keep an ordinary storage-backed fallback underneath the
     * typed windows above so firmware probes do not fault on an unmodelled
     * register. */
    best1700_aon_add(&core->aon_generic, &core->space,
                     BEST1700_AON_GENERIC_BASE, -1);
    if (index == 0) {
        memory_region_init_io(&s->ispi_region, NULL, &best1700_ispi_ops, s,
                              "best1700.ispi", BEST1700_ISPI_SIZE);
        memory_region_add_subregion_overlap(&core->space, BEST1700_ISPI_BASE,
                                            &s->ispi_region, 2);
    } else if (core->real_cp) {
        memory_region_init_alias(&core->sys_ispi, OBJECT(s),
            "best1700.cp.sys-ispi", &s->ispi_region, 0, BEST1700_ISPI_SIZE);
        memory_region_add_subregion_overlap(&core->space, BEST1700_ISPI_BASE,
                                             &core->sys_ispi, 2);
    }
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.vectors", name);
    memory_region_init_ram(&core->vectors, NULL, region_name,
                           0x1000, &error_fatal);
    memory_region_add_subregion(&core->space, 0, &core->vectors);
    MemoryRegion *dtcm_view = &core->ram;
    if (core->secure_boot) {
        object_initialize_child(OBJECT(s), "tgu", &s->tgu, TYPE_BEST1700_TGU);
        /* Gates span architectural TCM offsets, retaining holes in ITCM. */
        memory_region_init(&s->itcm_storage, OBJECT(s), "best1700.itcm-storage", 0x200000);
        memory_region_init_alias(&s->itcm_ram, OBJECT(s), "best1700.itcm-ram",
                                 &core->low_ram, 0, BEST1700_LOW_RAM_SIZE);
        memory_region_add_subregion(&s->itcm_storage, BEST1700_LOW_RAM_BASE,
                                    &s->itcm_ram);
        memory_region_init_alias(&s->itcm_vectors, OBJECT(s), "best1700.itcm-vectors",
                                 &core->vectors, 0, 0x1000);
        memory_region_add_subregion(&s->itcm_storage, 0, &s->itcm_vectors);
        memory_region_init_alias(&s->dtcm_storage, OBJECT(s), "best1700.dtcm-storage",
                                 &core->ram, 0, BEST1700_M55_DTCM_SIZE);
        object_property_set_link(OBJECT(&s->tgu), "itcm-downstream",
                                  OBJECT(&s->itcm_storage), &error_fatal);
        object_property_set_link(OBJECT(&s->tgu), "dtcm-downstream",
                                  OBJECT(&s->dtcm_storage), &error_fatal);
        object_property_set_link(OBJECT(&s->tgu), "armv7m",
                                  OBJECT(&core->cpu), &error_fatal);
        sysbus_realize(SYS_BUS_DEVICE(&s->tgu), &error_fatal);
        MemoryRegion *itcm_view = sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->tgu), 1);
        dtcm_view = sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->tgu), 2);
        memory_region_add_subregion_overlap(&core->space, 0, itcm_view, 3);
        memory_region_add_subregion_overlap(&core->space, BEST1700_RAM_BASE,
                                             dtcm_view, 3);
        memory_region_init_alias(&core->secure_itcm, OBJECT(s),
            "best1700.secure-itcm", itcm_view, BEST1700_LOW_RAM_BASE,
            BEST1700_LOW_RAM_SIZE);
        memory_region_add_subregion(&core->space, 0x04100000, &core->secure_itcm);
        memory_region_init_alias(&core->secure_dtcm, OBJECT(s),
            "best1700.secure-dtcm", dtcm_view, 0, BEST1700_M55_DTCM_SIZE);
        memory_region_add_subregion_overlap(&core->space, 0x24000000,
                                             &core->secure_dtcm, 2);
        memory_region_init_alias(&core->secure_peripherals, OBJECT(s),
            "best1700.secure-peripherals", &core->space, 0x40000000, 0x00400000);
        memory_region_add_subregion(&core->space, 0x44000000,
                                    &core->secure_peripherals);
    }
    if (index != 2) {
        /* Preserve the complete core ITCM view, including the TGU overlay
         * when enabled. The AXI window must not address separate RAM. */
        g_snprintf(region_name, sizeof(region_name), "best1700.%s.itcm-axi", name);
        memory_region_init_alias(&core->itcm_axi, NULL, region_name,
                                 &core->space, 0, 0x00200000);
        memory_region_add_subregion_overlap(&core->space,
            index == 1 ? 0x20e00000 : 0x21800000, &core->itcm_axi, 1);
        g_snprintf(region_name, sizeof(region_name), "best1700.%s.dtcm-axi", name);
        memory_region_init_alias(&core->dtcm_axi, NULL, region_name,
                                 dtcm_view, 0, BEST1700_M55_DTCM_SIZE);
        memory_region_add_subregion_overlap(&core->space,
            index == 1 ? BEST1700_M55C1_DTCM_AXI_BASE : BEST1700_M55_DTCM_AXI_BASE,
            &core->dtcm_axi, 1);
    }
    memory_region_init_alias(&core->shared, NULL, "best1700.shared",
                             &s->shared_storage, 0, BEST1700_SHARED_SIZE);
    /* The shared window is also inside the system RAM aperture.  Give the
     * alias priority so all CPU address spaces see the same backing store. */
    memory_region_add_subregion_overlap(&core->space, BEST1700_SHARED_BASE,
                                        &core->shared, 1);
    memory_region_init_io(&core->doorbell, NULL, &best1700_mmio_ops, s,
                          "best1700.doorbell", BEST1700_DOORBELL_SIZE);
    memory_region_add_subregion(&core->space, s->doorbell_base,
                                &core->doorbell);
    g_snprintf(region_name, sizeof(region_name), "best1700.%s.address-space",
               name);
    address_space_init(&core->address_space, &core->space, region_name);

    device = DEVICE(&core->cpu);
    qdev_prop_set_uint32(device, "num-irq", 128);
    /* Two M55 cores and a separate M33 BTH subsystem. TEE uses AP secure state. */
    qdev_prop_set_string(device, "cpu-type",
                         index == 2 ? ARM_CPU_TYPE_NAME("cortex-m33") :
                                      ARM_CPU_TYPE_NAME("cortex-m55"));
    if (core->real_bth || core->real_cp) {
        qdev_prop_set_bit(device, "start-powered-off", true);
    }
    qdev_connect_clock_in(device, "cpuclk", s->sysclk);
    qdev_connect_clock_in(device, "refclk", s->refclk);
    object_property_set_link(OBJECT(&core->cpu), "memory",
                             OBJECT(&core->space), &error_fatal);
    if (core->secure_boot) {
        object_property_set_link(OBJECT(&core->cpu), "idau", OBJECT(s), &error_fatal);
    }
    sysbus_realize(SYS_BUS_DEVICE(&core->cpu), &error_fatal);
    best1700_map_memory(s, core);
    best1700_uart_set_irq(&core->uart0, core->real_bth ? s->bth_irq[44] :
                             qdev_get_gpio_in(device, 55));
    best1700_uart_set_irq(&core->uart1, core->real_bth ? s->bth_irq[45] :
                             qdev_get_gpio_in(device, 56));
    best1700_uart_set_irq(&core->uart2, core->real_bth ? s->bth_irq[46] :
                             qdev_get_gpio_in(device, 57));
    if (core->secure_boot) {
        memory_region_add_subregion_overlap(&core->cpu.container, 0xe001e000,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->tgu), 0), 1);
    }
    core->dma_irq[0] = core->real_bth ? s->bth_irq[BEST1700_DMA0_IRQ] :
        qdev_get_gpio_in(DEVICE(&core->cpu), BEST1700_DMA0_IRQ);
    core->dma_irq[1] = core->real_bth ? s->bth_irq[BEST1700_DMA1_IRQ] :
        qdev_get_gpio_in(DEVICE(&core->cpu), BEST1700_DMA1_IRQ);
    qemu_irq_lower(core->dma_irq[0]);
    qemu_irq_lower(core->dma_irq[1]);
    core->dma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, best1700_dma_tick, core);
    best1700_uart_set_dma_notify(&core->uart0, best1700_uart_dma_notify, core);
    best1700_uart_set_dma_notify(&core->uart1, best1700_uart_dma_notify, core);
    best1700_uart_set_dma_notify(&core->uart2, best1700_uart_dma_notify, core);
    if (!core->real_bth) {
        for (unsigned timer = 0; timer < 2; timer++) {
            best1700_aon_set_timer_irq(&core->aon_timer0, timer,
                                       qdev_get_gpio_in(device, 58 + timer));
            best1700_aon_set_timer_irq(&core->aon_timer1, timer,
                                       qdev_get_gpio_in(device, 60 + timer));
            best1700_aon_set_timer_irq(&core->sys_timer0, timer,
                                       qdev_get_gpio_in(device, 66 + timer));
        }
    }
    if (core->real_bth) {
        static const unsigned bth_timer_irq[] = { 19, 23, 25 };

        for (unsigned i = 0; i < BEST1700_BTH_TIMING_COUNT; i++) {
            for (unsigned timer = 0; timer < 2; timer++) {
                best1700_aon_set_timer_irq(&s->bth_timing.timers[i], timer,
                    s->bth_irq[bth_timer_irq[i] + timer]);
            }
            best1700_aon_set_pc(&s->bth_timing.timers[i],
                                  &core->cpu.cpu->env.regs[15]);
        }
    }
    best1700_apb_window_set_pc(&core->bth_periph,
                               &core->cpu.cpu->env.regs[15]);
    best1700_aon_set_pc(&core->aon_cmu, &core->cpu.cpu->env.regs[15]);
    best1700_aon_set_pc(&core->aon_wdt, &core->cpu.cpu->env.regs[15]);
    best1700_aon_set_pc(&core->aon_timer0, &core->cpu.cpu->env.regs[15]);
    best1700_aon_set_pc(&core->aon_timer1, &core->cpu.cpu->env.regs[15]);
    best1700_aon_set_pc(&core->sys_timer0, &core->cpu.cpu->env.regs[15]);
    best1700_aon_set_pc(&core->aon_psc, &core->cpu.cpu->env.regs[15]);
    best1700_aon_set_pc(&core->aon_generic, &core->cpu.cpu->env.regs[15]);
    best1700_uart_set_pc(&core->uart0, &core->cpu.cpu->env.regs[15]);
    best1700_uart_set_pc(&core->uart1, &core->cpu.cpu->env.regs[15]);
    best1700_uart_set_pc(&core->uart2, &core->cpu.cpu->env.regs[15]);
    if (execute) {
        bool have_nor = s->nor_image && *s->nor_image;

        if (!s->parent_obj.kernel_filename && !have_nor) {
            error_setg(&error_fatal, "miband-best1700 requires a NOR image: -machine nor-image=FILE (the image builder's nor-full.bin) or -kernel FILE");
        }
        if (have_nor) {
            /* decode the whole NOR image from offset 0; a -kernel file, if also given, is laid over it afterwards */
            best1700_load_image(core, s->nor_image, "nor-image");
        }
        if (s->parent_obj.kernel_filename) {
            s4_note_file("kernel", s->parent_obj.kernel_filename);   /* S5: digest of the file about to be loaded */
        }
        armv7m_load_kernel(core->cpu.cpu, s->parent_obj.kernel_filename,
                           flash_base + code_offset, BEST1700_FLASH_SIZE - code_offset);
        if (core->secure_boot) {
            best1700_load_secure_image(s, core);
        } else if (!have_nor) {
            best1700_seed_boot_rom(core);
        }
    } else {
        const char *image = index == 1 ? s->cp_image : s->bth_image;
        best1700_load_image(core, image, index == 1 ? "cp-image" : "bth-image");
        if (!core->real_bth && !core->real_cp) {
            best1700_stub_code(core);
        }
        armv7m_load_kernel(core->cpu.cpu, NULL, 0, BEST1700_FLASH_SIZE);
    }
    best1700_core_reset(core);
    best1700_write_vectors(core);
    core->ready = true;
}

static void best1700_connect_cp_memory(Best1700MachineState *s)
{
    Best1700Core *ap = &s->core[0];
    Best1700Core *cp = &s->core[1];
    MemoryRegion *ap_itcm = &ap->itcm_axi;
    MemoryRegion *ap_dtcm = &ap->dtcm_axi;
    static const hwaddr sys_base[] = {
        BEST1700_SYS_SRAM_BASE, BEST1700_SYS_SRAM_DATA_BASE,
    };

    /* Bus masters use the peer's physical TCM storage through its AXI view;
     * the two processors' local TCM addresses must remain independent. */
    memory_region_init_alias(&s->cp_itcm_view, OBJECT(s),
        "best1700.ap.cp-itcm", &cp->itcm_axi, 0, 0x200000);
    memory_region_add_subregion_overlap(&ap->space, BEST1700_CP_ITCM_AXI_BASE,
                                        &s->cp_itcm_view, 2);
    memory_region_init_alias(&s->cp_dtcm_view, OBJECT(s),
        "best1700.ap.cp-dtcm", &cp->dtcm_axi, 0, BEST1700_M55_DTCM_SIZE);
    memory_region_add_subregion_overlap(&ap->space, BEST1700_CP_DTCM_AXI_BASE,
                                        &s->cp_dtcm_view, 2);
    if (s->secure_boot) {
        ap_itcm = best1700_master_gate_init(&s->cp_ap_itcm_gate, OBJECT(s),
            "best1700.cp.ap-itcm-master", &s->sec,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->tgu), 1));
        ap_dtcm = best1700_master_gate_init(&s->cp_ap_dtcm_gate, OBJECT(s),
            "best1700.cp.ap-dtcm-master", &s->sec,
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->tgu), 2));
        memory_region_init(&s->cp_sram_master_view, OBJECT(s),
            "best1700.cp.sram-masters",
            BEST1700_SYS_SRAM_BANKS * BEST1700_SYS_SRAM_BANK_SIZE);
        for (unsigned i = 0; i < BEST1700_SYS_SRAM_BANKS; i++) {
            g_autofree char *name = g_strdup_printf("best1700.cp.sram%u-master", i);
            MemoryRegion *view = best1700_master_gate_init(&s->cp_sram_gate[i],
                OBJECT(s), name, &s->sec,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->sram_mpc[i]), 1));

            memory_region_add_subregion(&s->cp_sram_master_view,
                i * BEST1700_SYS_SRAM_BANK_SIZE, view);
        }
    }
    memory_region_init_alias(&s->cp_ap_itcm_view, OBJECT(s),
        "best1700.cp.ap-itcm", ap_itcm, 0, 0x200000);
    memory_region_add_subregion_overlap(&cp->space, 0x21800000,
                                        &s->cp_ap_itcm_view, 2);
    memory_region_init_alias(&s->cp_ap_dtcm_view, OBJECT(s),
        "best1700.cp.ap-dtcm", ap_dtcm, 0, BEST1700_M55_DTCM_SIZE);
    memory_region_add_subregion_overlap(&cp->space, BEST1700_M55_DTCM_AXI_BASE,
                                        &s->cp_ap_dtcm_view, 2);
    for (unsigned i = 0; i < G_N_ELEMENTS(sys_base); i++) {
        g_autofree char *name = g_strdup_printf("best1700.cp.sys-sram%u", i);

        memory_region_init_alias(&s->cp_sys_sram[i], OBJECT(s), name,
            s->secure_boot ? &s->cp_sram_master_view : &ap->space,
            s->secure_boot ? 0 : sys_base[i],
            BEST1700_SYS_SRAM_BANKS * BEST1700_SYS_SRAM_BANK_SIZE);
        memory_region_add_subregion_overlap(&cp->space, sys_base[i],
                                             &s->cp_sys_sram[i], 3);
    }
}

/* DSP reset, runstall and core-wait are hardware controls. Image addresses
 * and the software peer protocol belong to the configured HIFI endpoint. */
static void best1700_dsp_update(Best1700MachineState *s)
{
    best1700_hifi4_pause(s->hifi4,
                         s->dsp_reset_asserted || (s->dsp_runstall & 1) ||
                         s->dsp_core_wait);
    if (!s->dsp_reset_asserted && !(s->dsp_runstall & 1) &&
        !s->dsp_core_wait && !s->dsp_started) {
        s->dsp_started = true;
        best1700_hifi4_start(s->hifi4, s->dsp_vector);
    }
}

static uint32_t best1700_dsp_aon_read(void *opaque, hwaddr offset,
                                      uint32_t *value)
{
    Best1700MachineState *s = opaque;

    switch (offset) {
    case 0xc4:
        *value = 0;
        return 1u << 10;
    case 0xc8:
    case 0xcc:
        *value = s->dsp_reset_asserted ? 0 : 1u << 10;
        return 1u << 10;
    case 0x160:
        *value = s->dsp_runstall;
        return 3;
    case 0x164:
        *value = s->dsp_vector;
        return UINT32_MAX;
    case 0x1a4:
        *value = s->dsp_core_wait;
        return 1u << 2;
    default:
        return 0;
    }
}

static uint32_t best1700_dsp_aon_write(void *opaque, hwaddr offset,
                                       uint32_t value, uint32_t lane_mask)
{
    Best1700MachineState *s = opaque;
    uint32_t handled;

    switch (offset) {
    case 0xc4:
    case 0xc8:
    case 0xcc:
        handled = 1u << 10;
        if (value & lane_mask & handled) {
            if (offset != 0xcc) {
                best1700_hifi4_reset(s->hifi4);
                s->dsp_started = false;
            }
            if (offset != 0xc4) {
                s->dsp_reset_asserted = offset == 0xc8;
            }
        }
        break;
    case 0x160:
        handled = 3;
        lane_mask &= handled;
        s->dsp_runstall = (s->dsp_runstall & ~lane_mask) | (value & lane_mask);
        break;
    case 0x164:
        handled = UINT32_MAX;
        s->dsp_vector = (s->dsp_vector & ~lane_mask) | (value & lane_mask);
        break;
    case 0x1a4:
        handled = 1u << 2;
        lane_mask &= handled;
        s->dsp_core_wait = (s->dsp_core_wait & ~lane_mask) | (value & lane_mask);
        break;
    default:
        return 0;
    }
    best1700_dsp_update(s);
    return handled;
}

static void best1700_dsp_reset(Best1700MachineState *s)
{
    best1700_hifi4_reset(s->hifi4);
    s->dsp_reset_asserted = true;
    s->dsp_started = false;
    s->dsp_runstall = 1;
    s->dsp_core_wait = 1u << 2;
    s->dsp_vector = 0;
}

static void best1700_fa_adv_reset(Best1700MachineState *s);

/*
 * HARNESS ASSUMPTION H89 (EMU-ONLY, off unless OURS_FLASH_REMAP=1): remap windows of the AP NOR
 * controller (BEST1700_FLASH_CTRL_BASE only; other controllers are ignored).  Register layout, four
 * windows idx 0..3: +0x70+4*idx window start, +0x80+4*idx window end (inclusive), +0x90+4*idx target,
 * all flash offsets; +0xb0 bit 0 enables remapping and bit (1 + idx) enables window idx.
 * GUESS (not read from hardware): the effect.  With bit 0 and bit (1 + idx) set, and start, end + 1 and
 * target 4 KiB aligned and inside the flash, reads and fetches through the controller's memory windows
 * (the cached flash window and its non-cached alias 0x20000000 above it) at flash offsets [start, end]
 * return the bytes at target + (offset - start); programming and erase through the command path are not
 * remapped; a change takes effect at the register write; a reset of the controller clears it (its
 * registers reset).  A remap that a boot ROM would set before the guest runs is the optional preset H91
 * (OURS_BOOT_REMAP=1, values from the profile, see ours_boot_remap_apply); without it none is set.
 */
static Best1700FlashState *ours_remap_fs;   /* the AP NOR controller; other controllers are ignored */
static Best1700Core *ours_remap_core;
static MemoryRegion ours_remap_mr[4][2];
static bool ours_remap_live[4];
static uint32_t ours_remap_cur[4][3];

static void ours_remap_watch(Best1700FlashState *fs, hwaddr offset, uint32_t value)
{
    Best1700Core *core = ours_remap_core;
    uint32_t en = fs->regs[0xb0 / 4];

    if (fs != ours_remap_fs) {
        return;
    }
    if (offset != 0xb0 && !(offset >= 0x70 && offset < 0xa0)) {
        return;
    }
    for (unsigned idx = 0; idx < 4; idx++) {
        uint32_t start = fs->regs[(0x70 + 4 * idx) / 4];
        uint32_t end = fs->regs[(0x80 + 4 * idx) / 4];
        uint32_t target = fs->regs[(0x90 + 4 * idx) / 4];
        /* end < BEST1700_FLASH_SIZE bounds end - start; the target test is written so that it cannot wrap at 32 bits */
        bool want = (en & 1) && (en & (2u << idx)) && end >= start &&
                    end < BEST1700_FLASH_SIZE && !(start & 0xfff) &&
                    !((end + 1) & 0xfff) && !(target & 0xfff) &&
                    target < BEST1700_FLASH_SIZE && end - start < BEST1700_FLASH_SIZE - target;
        int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        if (want && ours_remap_live[idx] && ours_remap_cur[idx][0] == start &&
            ours_remap_cur[idx][1] == end && ours_remap_cur[idx][2] == target) {
            continue;
        }
        if (!want && !ours_remap_live[idx]) {
            continue;
        }
        if (ours_remap_live[idx]) {
            memory_region_del_subregion(&core->space, &ours_remap_mr[idx][0]);
            memory_region_del_subregion(&core->space, &ours_remap_mr[idx][1]);
            object_unparent(OBJECT(&ours_remap_mr[idx][0]));
            object_unparent(OBJECT(&ours_remap_mr[idx][1]));
            ours_remap_live[idx] = false;
            fprintf(stderr, "ours-remap: idx %u off t=%" PRId64 ".%09" PRId64 " s (H89, effect GUESS)\n",
                    idx, ns / 1000000000, ns % 1000000000);
        }
        if (want) {
            char name[64];
            for (unsigned w = 0; w < 2; w++) {
                g_snprintf(name, sizeof(name), "ours-remap%u-%s", idx, w ? "nc" : "c");
                memory_region_init_alias(&ours_remap_mr[idx][w], NULL, name, &core->flash,
                                         target, (uint64_t)end - start + 1);
                memory_region_add_subregion_overlap(&core->space,
                    core->flash_base + (w ? 0x20000000u : 0) + start, &ours_remap_mr[idx][w], 1);
            }
            ours_remap_live[idx] = true;
            ours_remap_cur[idx][0] = start;
            ours_remap_cur[idx][1] = end;
            ours_remap_cur[idx][2] = target;
            fprintf(stderr, "ours-remap: idx %u on: flash 0x%06x..0x%06x reads 0x%06x.. t=%" PRId64 ".%09" PRId64
                    " s (H89, effect GUESS)\n", idx, start, end, target, ns / 1000000000, ns % 1000000000);
        }
    }
}

/*
 * Chip reset (HARNESS ASSUMPTION H86, EMU-ONLY, off unless OURS_CHIP_RESET=1).
 * Trigger (INFERRED, not read from hardware): bit 14 of the reset-set word
 * 0xc8 of the AP's AON CMU.  A write that sets it requests one system reset;
 * further such writes before the reset is processed are counted, not
 * requested again.  An earlier AON CMU 0x84 := 1 write is only noted in the
 * request's log line.  Kept across the reset (GUESS: device
 * behaviour not established): the whole AON CMU word 0x38 of every core's
 * AON CMU copy, all RAM, NOR and NAND contents, the virtual clock and the
 * PMU calendar statics.  Reset to defaults: everything best1700_reset already
 * resets (all other AON CMU and PSC registers included), the PMU ISPI
 * register file (best1700_ispi_init values, endpoints kept), the boot vectors.
 */
static struct {
    bool on;
    bool pending;
    bool saw84;
    bool zero38;        /* H90: the pending reset sets the boot-mode word of every core to 0 */
    unsigned requests;
    unsigned repeats;
} ours_cr;

/*
 * H86, OURS_CHIP_RESET=1 only: keep the AP NOR across a trapped reset.  The -kernel image is
 * loaded by armv7m_load_kernel as a QEMU ROM blob; with secure-boot the flash is reached through the MPC
 * view, so the blob is not a plain ROM region and hw/core/loader.c rom_reset() writes it again at every
 * system reset: a word the guest programmed inside the -kernel range before the reset would read back as
 * the loaded image's byte after it.  best1700_reset (registered before rom_reset)
 * copies the AP NOR aside for a trapped reset; ours_cr_nor_restore (registered at the first request, so it
 * runs after rom_reset) copies it back.  The tee image and the BTH/CP images are loaded by memcpy and were
 * already kept.
 */
static Best1700MachineState *ours_cr_machine;
static uint8_t *ours_cr_nor_copy;
static bool ours_cr_nor_saved;
static bool ours_cr_nor_handler;

static void ours_cr_nor_restore(void *opaque)
{
    Best1700MachineState *s = opaque;
    uint8_t *flash;
    size_t diff = 0;

    if (!ours_cr_nor_saved) {
        return;
    }
    flash = memory_region_get_ram_ptr(&s->core[0].flash);
    for (size_t i = 0; i < BEST1700_FLASH_SIZE; i++) {
        diff += flash[i] != ours_cr_nor_copy[i];
    }
    memcpy(flash, ours_cr_nor_copy, BEST1700_FLASH_SIZE);
    ours_cr_nor_saved = false;
    fprintf(stderr, "ours-reset: AP NOR kept across the reset (%zu bytes undone after the loader's"
            " ROM reset) (HARNESS ASSUMPTION H86)\n", diff);
}

/* Request one trapped reset (the H86 trigger, an H90 entry or the scenario action). */
static void ours_cr_request(Best1700Aon *aon)
{
    int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!ours_cr_nor_handler && ours_cr_machine) {   /* runs after rom_reset (registered later) */
        qemu_register_reset(ours_cr_nor_restore, ours_cr_machine);
        ours_cr_nor_handler = true;
    }
    ours_cr.pending = true;
    ours_cr.requests++;
    fprintf(stderr, "ours-reset: request n=%u bootmode=%08" PRIx32
            " t=%" PRId64 ".%09" PRId64 " s 0x84-seen=%d"
            " (HARNESS ASSUMPTION H86)\n", ours_cr.requests,
            aon->regs[0x38 >> 2], ns / 1000000000, ns % 1000000000,
            ours_cr.saw84);
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void ours_cr_aon_write(Best1700Aon *aon, hwaddr address,
                              uint64_t value, unsigned size)
{
    unsigned shift = (address & 3) * 8;
    uint32_t mask = (size == 1 ? 0xffu : size == 2 ? 0xffffu : UINT32_MAX)
                    << shift;
    uint32_t v = ((uint32_t)value << shift) & mask;
    hwaddr word = address & ~(hwaddr)3;

    if (word == 0x84 && (v & 1)) {
        ours_cr.saw84 = true;
        return;
    }
    if (word != 0xc8 || !(v & (1u << 14))) {
        return;
    }
    if (ours_cr.pending) {
        ours_cr.repeats++;
        return;
    }
    ours_cr_request(aon);
}

/*
 * HARNESS ASSUMPTION H90 (EMU-ONLY, OURS_CHIP_RESET_INJECT, needs OURS_CHIP_RESET=1): warm resets at times the
 * user chooses, without the guest asking.  The variable is a comma list of at most OURS_CR_INJECT_MAX entries
 * in ascending order of virtual time:
 *   <ms>:<hex bits>  at virtual time ms, OR the bits into the boot-mode word (AON CMU 0x38) of the application
 *                    core, then clear the bits of the profile key chip_reset.inject_clear (default: none), and
 *                    request the same reset as the H86 trigger (bits 0: a reset with nothing changed first, no OR
 *                    and no clear);
 *   <ms>:z           at virtual time ms, request that reset and set the boot-mode word of every core to 0
 *                    after it.  RAM, NOR, NAND and the clock are kept as for every trapped reset: it is a reset
 *                    with the boot-mode word cleared, nothing more.
 * An entry that comes due while a reset is pending is logged and dropped (its bits stay ORed in).  The
 * scenario action "chip-reset" (hw/arm/ours_input_sock.c) takes the same path.  Not a model of anything the
 * guest does: the guest's own register writes before a reset do not happen.
 */
#define OURS_CR_INJECT_MAX 16
#define OURS_CR_INJECT_MAX_MS 86400000ull   /* one day of virtual time, as for scenario times */
static QEMUTimer *ours_cr_inject_timer;
static struct {
    uint64_t ms;
    uint32_t bits;
    bool zero;
} ours_cr_inject[OURS_CR_INJECT_MAX];
static unsigned ours_cr_inject_n, ours_cr_inject_next;
static uint32_t ours_cr_inject_clear;   /* profile key chip_reset.inject_clear */
static Best1700Aon *ours_cr_aon;        /* the application core's AON CMU */

OursCrAction ours_chip_reset_action(uint32_t bits, bool zero, const char *who)
{
    Best1700Aon *aon = ours_cr_aon;
    int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!ours_cr.on || !aon) {
        return OURS_CR_ACTION_OFF;
    }
    if (zero) {
        fprintf(stderr, "ours-reset: %s t=%" PRId64 ".%09" PRId64 " s: reset with the boot-mode word"
                " cleared after it (HARNESS ASSUMPTION H90)\n", who, ns / 1000000000, ns % 1000000000);
    } else if (bits) {
        uint32_t was = aon->regs[0x38 >> 2];

        aon->regs[0x38 >> 2] = (was | bits) & ~ours_cr_inject_clear;
        fprintf(stderr, "ours-reset: %s t=%" PRId64 ".%09" PRId64 " s: 0x38 |= %08" PRIx32 ", &= ~%08" PRIx32
                ": %08" PRIx32 " -> %08" PRIx32 " (HARNESS ASSUMPTION H90)\n", who, ns / 1000000000,
                ns % 1000000000, bits, ours_cr_inject_clear, was, aon->regs[0x38 >> 2]);
    } else {   /* bits 0: nothing changed first (neither the OR nor the inject_clear bits) */
        fprintf(stderr, "ours-reset: %s t=%" PRId64 ".%09" PRId64 " s: reset with the boot-mode word left at %08"
                PRIx32 " (HARNESS ASSUMPTION H90)\n", who, ns / 1000000000, ns % 1000000000, aon->regs[0x38 >> 2]);
    }
    if (ours_cr.pending) {
        fprintf(stderr, "ours-reset: %s dropped: a reset is already pending (HARNESS ASSUMPTION H90)\n", who);
        return OURS_CR_ACTION_DROPPED;
    }
    ours_cr.zero38 = zero;
    ours_cr_request(aon);
    return OURS_CR_ACTION_REQUESTED;
}

static void ours_cr_inject_fire(void *opaque)
{
    unsigned k = ours_cr_inject_next++;
    char who[32];

    g_snprintf(who, sizeof(who), "injected entry %u", k + 1);
    ours_chip_reset_action(ours_cr_inject[k].bits, ours_cr_inject[k].zero, who);
    if (ours_cr_inject_next < ours_cr_inject_n) {
        timer_mod(ours_cr_inject_timer, (int64_t)ours_cr_inject[ours_cr_inject_next].ms * 1000000);
    }
}

/* Parse OURS_CHIP_RESET_INJECT (see H90 above); false on a malformed list. */
static bool ours_cr_inject_parse(const char *inj)
{
    const char *p = inj;

    for (;;) {
        unsigned long long ms;
        unsigned long long bits = 0;
        bool zero = false;
        char *end = NULL;

        if (!g_ascii_isdigit(*p)) {
            return false;
        }
        errno = 0;
        ms = strtoull(p, &end, 10);
        if (errno || *end != ':' || ms > OURS_CR_INJECT_MAX_MS) {
            return false;
        }
        p = end + 1;
        if (*p == 'z' && (p[1] == ',' || !p[1])) {
            zero = true;
            end = (char *)p + 1;
        } else {
            if (!g_ascii_isxdigit(*p)) {
                return false;
            }
            errno = 0;
            bits = strtoull(p, &end, 16);
            if (errno || bits > UINT32_MAX || (*end && *end != ',')) {
                return false;
            }
        }
        if (ours_cr_inject_n == OURS_CR_INJECT_MAX ||
            (ours_cr_inject_n && ms < ours_cr_inject[ours_cr_inject_n - 1].ms)) {
            return false;
        }
        ours_cr_inject[ours_cr_inject_n].ms = ms;
        ours_cr_inject[ours_cr_inject_n].bits = bits;
        ours_cr_inject[ours_cr_inject_n].zero = zero;
        ours_cr_inject_n++;
        if (!*end) {
            return true;
        }
        p = end + 1;
    }
}

static void ours_cr_arm(Best1700MachineState *s)
{
    const char *cr = getenv("OURS_CHIP_RESET");
    const char *inj = getenv("OURS_CHIP_RESET_INJECT");
    uint64_t clear;

    if (!cr || !*cr) {
        if (inj && *inj) {
            error_report("OURS_CHIP_RESET_INJECT needs OURS_CHIP_RESET=1 (the injected resets take its path)");
            exit(1);
        }
        return;
    }
    if (strcmp(cr, "1") != 0) {
        error_report("OURS_CHIP_RESET must be exactly 1 (or unset/empty for off), got '%s'", cr);
        exit(1);
    }
    ours_cr.on = true;
    ours_cr_machine = s;
    ours_cr_sysctrl_8c = true;
    best1700_ispi_reg0_keys_not_stored = true;
    best1700_aon_watch_write = ours_cr_aon_write;
    best1700_aon_watch = &s->core[0].aon_cmu;
    ours_cr_aon = &s->core[0].aon_cmu;
    if (ours_fwprofile_opt_u64("OURS_CHIP_RESET", "chip_reset.inject_clear", &clear)) {   /* H90: optional, default 0 */
        if (clear > UINT32_MAX) {
            error_report("OURS_CHIP_RESET: profile key 'chip_reset.inject_clear' (0x%" PRIx64 ") must fit in 32 bits",
                         clear);
            exit(1);
        }
        ours_cr_inject_clear = clear;
    }
    if (inj && *inj) {
        if (!ours_cr_inject_parse(inj)) {
            error_report("OURS_CHIP_RESET_INJECT must be a comma list (ascending ms, at most %d entries) of"
                         " <ms>:<hex bits> or <ms>:z, ms at most %llu, bits at most 32 bits; got '%s'",
                         OURS_CR_INJECT_MAX, OURS_CR_INJECT_MAX_MS, inj);
            exit(1);
        }
        for (unsigned k = 0; k < ours_cr_inject_n; k++) {
            if (ours_cr_inject[k].zero) {
                fprintf(stderr, "ours-reset: inject armed: entry %u at %" PRIu64 " ms: reset with the boot-mode"
                        " word cleared after it; RAM, NOR and NAND kept (HARNESS ASSUMPTION H90)\n",
                        k + 1, ours_cr_inject[k].ms);
            } else if (!ours_cr_inject[k].bits) {
                fprintf(stderr, "ours-reset: inject armed: entry %u at %" PRIu64 " ms: reset with nothing changed"
                        " first (HARNESS ASSUMPTION H90)\n", k + 1, ours_cr_inject[k].ms);
            } else {
                fprintf(stderr, "ours-reset: inject armed: entry %u at %" PRIu64 " ms: 0x38 |= %08" PRIx32
                        ", &= ~%08" PRIx32 " (HARNESS ASSUMPTION H90)\n", k + 1, ours_cr_inject[k].ms,
                        ours_cr_inject[k].bits, ours_cr_inject_clear);
            }
        }
        ours_cr_inject_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ours_cr_inject_fire, NULL);
        timer_mod(ours_cr_inject_timer, (int64_t)ours_cr_inject[0].ms * 1000000);
    }
    fprintf(stderr, "ours-reset: armed: AP AON CMU 0xc8 bit 14 requests a system"
            " reset; AON 0x38, RAM, NOR, NAND and the clock are kept;"
            " SYSCTRL 0x8c bit 7 follows bit 5; PMU register 0 keys"
            " 0xcafe/0x5fee not stored (HARNESS ASSUMPTIONS H86, H87)%s\n",
            reboot_action == REBOOT_ACTION_SHUTDOWN ?
            "; WARNING: -no-reboot is set, the first request ends the run" : "");
}

/* Called at the end of best1700_reset for a reset that ours_cr requested. */
static void ours_cr_finish(Best1700MachineState *s, const uint32_t *keep38)
{
    Best1700IspiEndpoint endpoints[BEST1700_ISPI_CS_COUNT];
    int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
        s->core[i].aon_cmu.regs[0x38 >> 2] = ours_cr.zero38 ? 0 : keep38[i];
        best1700_write_vectors(&s->core[i]);
    }
    if (ours_cr.zero38) {   /* H90 "z" entry */
        fprintf(stderr, "ours-reset: boot-mode word set to 0 on every core (was %08" PRIx32 " on the AP);"
                " RAM, NOR and NAND kept (HARNESS ASSUMPTION H90)\n", keep38[0]);
    }
    memcpy(endpoints, s->ispi.endpoints, sizeof(endpoints));
    best1700_ispi_init(&s->ispi);
    memcpy(s->ispi.endpoints, endpoints, sizeof(endpoints));
    fprintf(stderr, "ours-reset: done n=%u bootmode=%08" PRIx32
            " %s t=%" PRId64 ".%09" PRId64 " s repeats=%u"
            " (HARNESS ASSUMPTION H86)\n", ours_cr.requests, keep38[0],
            ours_cr.zero38 ? "cleared" : "kept", ns / 1000000000, ns % 1000000000, ours_cr.repeats);
    ours_cr.pending = false;
    ours_cr.saw84 = false;
    ours_cr.zero38 = false;
    ours_cr.repeats = 0;
}

/*
 * HARNESS ASSUMPTION H91 (EMU-ONLY, off unless OURS_BOOT_REMAP=1, needs OURS_FLASH_REMAP=1): a remap preset that
 * stands in for a boot ROM or loader which turns a remap window on before the guest runs.  After every system reset
 * (the first boot, each H86 trapped reset and any other reset), once every reset handler has run (QEMU's loader and
 * the H86 NOR restore included), window 0 of the AP NOR controller is programmed with the profile keys
 * boot_remap.start, boot_remap.end (inclusive) and boot_remap.target and enabled (+0xb0 bits 0 and 1), as a guest
 * register write would do it.  With the keys boot_remap.if_offset and boot_remap.if_value it is done only when the
 * little-endian 32-bit NOR word at that flash offset holds that value.  Nothing here is read from a boot ROM: the
 * window, its place and the condition are the user's values.  It is applied after the CPU reset handlers have run,
 * so whatever they read from the flash at reset is read without the window.
 */
static bool ours_boot_remap_on;
static bool ours_boot_remap_cond;
static uint32_t ours_boot_remap_start, ours_boot_remap_end, ours_boot_remap_target;
static uint32_t ours_boot_remap_if_offset, ours_boot_remap_if_value;

static void ours_boot_remap_apply(Best1700MachineState *s)
{
    Best1700FlashState *fs = ours_remap_fs;

    if (!ours_boot_remap_on || !fs) {
        return;
    }
    if (ours_boot_remap_cond) {
        uint32_t w = ldl_le_p((uint8_t *)memory_region_get_ram_ptr(&s->core[0].flash) + ours_boot_remap_if_offset);

        if (w != ours_boot_remap_if_value) {
            fprintf(stderr, "ours-boot-remap: NOR word at 0x%06" PRIx32 " = 0x%08" PRIx32 ": no remap (HARNESS"
                    " ASSUMPTION H91)\n", ours_boot_remap_if_offset, w);
            return;
        }
    }
    fs->regs[0x70 / 4] = ours_boot_remap_start;
    fs->regs[0x80 / 4] = ours_boot_remap_end;
    fs->regs[0x90 / 4] = ours_boot_remap_target;
    fs->regs[0xb0 / 4] |= 3;
    ours_remap_watch(fs, 0xb0, fs->regs[0xb0 / 4]);
    if (ours_boot_remap_cond) {
        fprintf(stderr, "ours-boot-remap: NOR word at 0x%06" PRIx32 " = 0x%08" PRIx32 ": window 0 on before the"
                " guest runs (HARNESS ASSUMPTION H91)\n", ours_boot_remap_if_offset, ours_boot_remap_if_value);
    } else {
        fprintf(stderr, "ours-boot-remap: window 0 on before the guest runs (HARNESS ASSUMPTION H91)\n");
    }
}

/* Arm H91 from OURS_BOOT_REMAP and the profile (called after the OURS_FLASH_REMAP block). */
static void ours_boot_remap_arm(void)
{
    const char *br = getenv("OURS_BOOT_REMAP");
    uint64_t start, end, target, off = 0, val = 0;
    bool has_off, has_val;

    if (!br || !*br) {
        return;
    }
    if (strcmp(br, "1") != 0) {
        error_report("OURS_BOOT_REMAP must be exactly 1 (or unset/empty for off), got '%s'", br);
        exit(1);
    }
    if (!ours_remap_fs) {
        error_report("OURS_BOOT_REMAP=1 needs OURS_FLASH_REMAP=1 (the preset programs a window of that remap model)");
        exit(1);
    }
    start = ours_fwprofile_require_u64("OURS_BOOT_REMAP", "boot_remap.start");
    end = ours_fwprofile_require_u64("OURS_BOOT_REMAP", "boot_remap.end");
    target = ours_fwprofile_require_u64("OURS_BOOT_REMAP", "boot_remap.target");
    if (start > end || end >= BEST1700_FLASH_SIZE || (start & 0xfff) || ((end + 1) & 0xfff) ||
        (target & 0xfff) || target >= BEST1700_FLASH_SIZE || end - start >= BEST1700_FLASH_SIZE - target) {
        error_report("OURS_BOOT_REMAP: profile keys 'boot_remap.start' (0x%" PRIx64 "), 'boot_remap.end' (0x%" PRIx64
                     ") and 'boot_remap.target' (0x%" PRIx64 ") must give a window the NOR controller maps: start,"
                     " end + 1 and target 4 KiB aligned, start <= end, both ranges inside the 0x%x-byte flash",
                     start, end, target, BEST1700_FLASH_SIZE);
        exit(1);
    }
    has_off = ours_fwprofile_opt_u64("OURS_BOOT_REMAP", "boot_remap.if_offset", &off);
    has_val = ours_fwprofile_opt_u64("OURS_BOOT_REMAP", "boot_remap.if_value", &val);
    if (has_off != has_val) {
        error_report("OURS_BOOT_REMAP: the profile needs both 'boot_remap.if_offset' and 'boot_remap.if_value', or neither");
        exit(1);
    }
    if (has_off && ((off & 3) || off > BEST1700_FLASH_SIZE - 4 || val > UINT32_MAX)) {
        error_report("OURS_BOOT_REMAP: 'boot_remap.if_offset' (0x%" PRIx64 ") must be a 4-aligned flash offset below"
                     " 0x%x and 'boot_remap.if_value' (0x%" PRIx64 ") must fit in 32 bits", off,
                     BEST1700_FLASH_SIZE - 3, val);
        exit(1);
    }
    ours_boot_remap_on = true;
    ours_boot_remap_start = start;
    ours_boot_remap_end = end;
    ours_boot_remap_target = target;
    ours_boot_remap_cond = has_off;
    ours_boot_remap_if_offset = off;
    ours_boot_remap_if_value = val;
    if (has_off) {
        fprintf(stderr, "ours-boot-remap: armed: after every reset, if the NOR word at 0x%06" PRIx64 " is 0x%08" PRIx64
                ", window 0 = flash 0x%06" PRIx64 "..0x%06" PRIx64 " reads 0x%06" PRIx64 ".. (HARNESS ASSUMPTION H91)\n",
                off, val, start, end, target);
    } else {
        fprintf(stderr, "ours-boot-remap: armed: after every reset, window 0 = flash 0x%06" PRIx64 "..0x%06" PRIx64
                " reads 0x%06" PRIx64 ".. (HARNESS ASSUMPTION H91)\n", start, end, target);
    }
}

/* The machine's reset: every registered handler, then the H91 preset (nothing more when it is off). */
static void best1700_machine_reset(MachineState *machine, ShutdownCause reason)
{
    qemu_devices_reset(reason);
    ours_boot_remap_apply(MIBAND_BEST1700(machine));
}

static void ours_adv_cmd_reset(void);   /* OURS_BTC_ADV_CMD_DELAY_MS, see adv_cmd below */

static void best1700_reset(void *opaque)
{
    Best1700MachineState *s = opaque;
    bool warm = ours_cr.pending;
    uint32_t keep38[BEST1700_CORE_COUNT];

    if (s->hci_router && s->bt_initial_reset_seen) {
        best1700_hci_router_close(s->hci_router);
        vm_stop(RUN_STATE_SHUTDOWN);
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
        keep38[i] = s->core[i].aon_cmu.regs[0x38 >> 2];
    }
    if (warm) {   /* H86: keep the AP NOR (restored after rom_reset by ours_cr_nor_restore) */
        if (!ours_cr_nor_copy) {
            ours_cr_nor_copy = g_malloc(BEST1700_FLASH_SIZE);
        }
        memcpy(ours_cr_nor_copy, memory_region_get_ram_ptr(&s->core[0].flash), BEST1700_FLASH_SIZE);
        ours_cr_nor_saved = true;
    }
    s->bt_initial_reset_seen = true;
    best1700_rf_matrix_reset(&s->rf_matrix);
    miband_gpu_async_reset(&s->gpu);
    memset(s->gpu.states, 0, sizeof(s->gpu.states));
    s->gpu.clock_control = 0;
    s->gpu.intr_enable = 0;
    s->gpu.cmd_address = 0;
    s->gpu.cmd_size = 0;
    best1700_dsp_reset(s);
    best1700_memsc_reset(&s->sys_memsc);
    best1700_memsc_reset(&s->aon_memsc);
    for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
        s->core[i].ready = true;
        best1700_uart_reset(&s->core[i].uart0);
        best1700_uart_reset(&s->core[i].uart1);
        best1700_uart_reset(&s->core[i].uart2);
        timer_del(s->core[i].dma_timer);
        memset(s->core[i].dma_regs, 0, sizeof(s->core[i].dma_regs));
        memset(s->core[i].dma_pending, 0, sizeof(s->core[i].dma_pending));
        best1700_dma_refresh_irq(&s->core[i], 0);
        best1700_dma_refresh_irq(&s->core[i], 1);
        if (ours_dma2_on && ours_dma2_core == (void *)&s->core[i]) {   /* H88, OURS_DMA2=1 */
            memset(ours_dma2_regs, 0, sizeof(ours_dma2_regs));
            ours_dma2_pending = 0;
            best1700_dma_refresh_irq(&s->core[i], 2);
        }
        best1700_aon_reset(&s->core[i].aon_cmu);
        best1700_aon_reset(&s->core[i].aon_wdt);
        best1700_aon_reset(&s->core[i].aon_timer0);
        best1700_aon_reset(&s->core[i].aon_timer1);
        best1700_aon_reset(&s->core[i].sys_timer0);
        best1700_aon_set_frequency(&s->core[i].sys_timer0,
                                   BEST1700_SLOW_TIMER_HZ);
        s->core[i].sysctrl_regs[0x5c >> 2] = 0;
        s->core[i].sysctrl_regs[0x90 >> 2] = 0;
        s->core[i].sysctrl_regs[0x94 >> 2] = 0;
        best1700_cmu_clock_reset(s->core[i].sysctrl_regs,
                                G_N_ELEMENTS(s->core[i].sysctrl_regs),
                                BEST1700_CMU_SYS);
        s->core[i].sysctrl_regs[0x1a0 >> 2] = 0;
        best1700_aon_reset(&s->core[i].aon_psc);
        best1700_aon_reset(&s->core[i].aon_generic);
        s->core[i].fast_ticks = 0;
        s->core[i].fast_epoch_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    if (s->bth_real_boot) {
        best1700_sys_bth_ipc_reset(&s->sys_bth_ipc);
        best1700_bth_reset(&s->bth);
        best1700_bth_power_reset(&s->bth_power);
        memset(s->bth_irq_level, 0, sizeof(s->bth_irq_level));
        s->bth_wake_aggregate = false;
        for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_spi); i++) {
            best1700_spi_reset(&s->bth_spi[i]);
        }
        best1700_bth_timing_reset(&s->bth_timing);
        best1700_bth_memsc_reset(&s->bth_memsc);
        for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_cache); i++) {
            best1700_cache_reset(&s->bth_cache[i]);
        }
        for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_dma); i++) {
            best1700_dma_reset(&s->bth_dma[i]);
        }
        ours_codec_reset();
    }
    if (s->cp_real_boot) {
        best1700_m55_ipc_reset(&s->m55_ipc);
        best1700_cp_reset(&s->cp_control);
    }
    if (s->btc_real_boot) {
        s->btc_ipc_wake = false;
        best1700_btc_power_reset(&s->btc_power);
        best1700_btc_cmu_reset(&s->btc_cmu);
        best1700_btc_aon_reset(&s->btc_aon);
        best1700_btc_cpudump_reset(&s->btc_cpudump);
        best1700_btc_gpio_reset(&s->btc_gpio);
        best1700_btc_modem_reset(&s->btc_modem);
        best1700_btc_baseband_reset(&s->btc_baseband);
        best1700_btc_ipc_reset(&s->btc_ipc);
        best1700_fa_adv_reset(s);
        ours_adv_cmd_reset();
        best1700_dma_reset(&s->btc_dma);
        best1700_uart_reset(&s->btc_uart);
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(s->channels); i++) {
        s->channels[i].resets++;
        s->channels[i].tx_count = 0;
        s->channels[i].rx_count = 0;
        s->channels[i].registered = true;
        s->channels[i].ready = true;
        s->channels[i].shutdown = false;
    }
    if (s->bth_real_boot) {
        s->channels[1].registered = false;
        s->channels[1].ready = false;
    }
    if (s->cp_real_boot) {
        s->channels[0].registered = false;
        s->channels[0].ready = false;
    }
    if (warm) {
        ours_cr_finish(s, keep38);
    }
}

static char *best1700_get_profile(Object *obj, Error **errp)
{
    return g_strdup(MIBAND_BEST1700(obj)->profile_id);
}

static char *best1700_get_netdev(Object *obj, Error **errp)
{
    return g_strdup(MIBAND_BEST1700(obj)->netdev);
}

static void best1700_set_netdev(Object *obj, const char *value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "netdev is startup-only");
        return;
    }
    g_free(s->netdev);
    s->netdev = g_strdup(value);
}

static void best1700_set_profile(Object *obj, const char *value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "profile-id is startup-only");
        return;
    }
    g_free(s->profile_id);
    s->profile_id = g_strdup(value);
}

static char *best1700_get_image(Object *obj, Error **errp, char **slot)
{
    return g_strdup(*slot ? *slot : "");
}

static void best1700_set_image(Object *obj, const char *value, Error **errp,
                               char **slot)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "image paths are startup-only");
        return;
    }
    g_free(*slot);
    *slot = g_strdup(value);
}

static char *best1700_get_cp_image(Object *obj, Error **errp)
{
    return best1700_get_image(obj, errp, &MIBAND_BEST1700(obj)->cp_image);
}

static void best1700_set_cp_image(Object *obj, const char *value, Error **errp)
{
    best1700_set_image(obj, value, errp, &MIBAND_BEST1700(obj)->cp_image);
}

static char *best1700_get_bth_image(Object *obj, Error **errp)
{
    return best1700_get_image(obj, errp, &MIBAND_BEST1700(obj)->bth_image);
}

static void best1700_set_bth_image(Object *obj, const char *value, Error **errp)
{
    best1700_set_image(obj, value, errp, &MIBAND_BEST1700(obj)->bth_image);
}

static char *best1700_get_tee_image(Object *obj, Error **errp)
{
    return best1700_get_image(obj, errp, &MIBAND_BEST1700(obj)->tee_image);
}

static void best1700_set_tee_image(Object *obj, const char *value, Error **errp)
{
    best1700_set_image(obj, value, errp, &MIBAND_BEST1700(obj)->tee_image);
}

static char *best1700_get_nor_image(Object *obj, Error **errp)
{
    return best1700_get_image(obj, errp, &MIBAND_BEST1700(obj)->nor_image);
}

static void best1700_set_nor_image(Object *obj, const char *value, Error **errp)
{
    best1700_set_image(obj, value, errp, &MIBAND_BEST1700(obj)->nor_image);
}

static char *best1700_get_audio_image(Object *obj, Error **errp)
{
    return best1700_get_image(obj, errp, &MIBAND_BEST1700(obj)->audio_image);
}

static void best1700_set_audio_image(Object *obj, const char *value, Error **errp)
{
    best1700_set_image(obj, value, errp, &MIBAND_BEST1700(obj)->audio_image);
}

static char *best1700_get_audio_profile(Object *obj, Error **errp)
{
    return best1700_get_image(obj, errp,
                              &MIBAND_BEST1700(obj)->audio_endpoint_profile);
}

static void best1700_set_audio_profile(Object *obj, const char *value,
                                       Error **errp)
{
    best1700_set_image(obj, value, errp,
                        &MIBAND_BEST1700(obj)->audio_endpoint_profile);
}

static char *best1700_get_audio_status(Object *obj, Error **errp)
{
    return best1700_hifi4_status_json(MIBAND_BEST1700(obj)->hifi4);
}

static char *best1700_get_core_status(Object *obj, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    Best1700Core *bth = &s->core[2];
    Best1700Core *cp = &s->core[1];
    const char *cp_status = !s->cp_real_boot ? "stub" :
        cp->peer_reset_pending ? "reset-pending" :
        cp->peer_running ? "running" :
        s->cp_control.reset_asserted ? "held-reset" : "waiting";
    const char *bth_status = !s->bth_real_boot ? "stub" :
        best1700_bth_power_is_off(&s->bth_power) ? "power-gated" :
        best1700_bth_power_is_clock_stopped(&s->bth_power) ? "clock-stopped" :
        bth->peer_reset_pending ? "reset-pending" :
        bth->peer_running ? "running" : "held-reset";
    const char *btc_status = !s->btc_real_boot ? "disabled" :
        best1700_btc_power_is_off(&s->btc_power) ? "power-gated" :
        s->btc_core.peer_reset_pending ? "reset-pending" :
        s->btc_core.peer_running ? "running" : "held-reset";
    const char *audio_status = !s->hifi4 ? "scaffold" :
        best1700_hifi4_service_ready(s->hifi4) ? "service-ready" :
        s->dsp_reset_asserted ? "held-reset" : "endpoint";
    return g_strdup_printf("{\"ap\":\"%s\",\"cp\":\"%s\",\"bth\":\"%s\","
                           "\"tee\":\"%s\",\"audio\":\"%s\",\"btc\":\"%s\"}",
                           s->core[0].cpu.cpu->env.v7m.secure ? "secure" : "nonsecure",
                           cp_status, bth_status,
                           s->secure_boot ? "secure-world" : "endpoint",
                           audio_status, btc_status);
}

static char *best1700_get_cp_status(Object *obj, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);

    return g_strdup_printf("{\"mode\":\"%s\",\"vtor\":%u,"
        "\"reset_asserted\":%s,\"waiting\":%s}",
        s->cp_real_boot ? "hardware" : "stub", s->cp_control.vtor,
        s->cp_control.reset_asserted ? "true" : "false",
        s->cp_control.core_wait ? "true" : "false");
}

static char *best1700_get_bth_status(Object *obj, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);

    return g_strdup_printf("{\"mode\":\"%s\",\"ram_cfg\":%u,"
        "\"vtor\":%u,\"unsupported_accesses\":%" PRIu64 "}",
        s->bth_real_boot ? "hardware" : "stub", s->bth.ram_cfg,
        s->bth.vtor[0], s->bth.unsupported_accesses);
}

static char *best1700_get_ipc_status(Object *obj, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    g_autofree char *audio = s->hifi4 ? best1700_hifi4_status_json(s->hifi4) :
        g_strdup_printf("{\"model\":\"scaffold\",\"tx\":%u,\"rx\":%u,"
                        "\"ready\":%s,\"registered\":%s,\"resets\":%u}",
            s->channels[2].tx_count, s->channels[2].rx_count,
            s->channels[2].ready ? "true" : "false",
            s->channels[2].registered ? "true" : "false",
            s->channels[2].resets);
    return g_strdup_printf(
        "{\"ap-cp\":{\"tx\":%u,\"rx\":%u,\"ready\":%s,\"registered\":%s,\"resets\":%u},"
        "\"ap-bth\":{\"tx\":%u,\"rx\":%u,\"ready\":%s,\"registered\":%s,\"resets\":%u},"
        "\"ap-audio\":%s,"
        "\"ap-tee\":{\"tx\":%u,\"rx\":%u,\"ready\":%s,\"registered\":%s,\"resets\":%u}}",
        s->channels[0].tx_count, s->channels[0].rx_count,
        s->channels[0].ready ? "true" : "false", s->channels[0].registered ? "true" : "false", s->channels[0].resets,
        s->channels[1].tx_count, s->channels[1].rx_count,
        s->channels[1].ready ? "true" : "false", s->channels[1].registered ? "true" : "false", s->channels[1].resets,
        audio,
        s->channels[3].tx_count, s->channels[3].rx_count,
        s->channels[3].ready ? "true" : "false", s->channels[3].registered ? "true" : "false", s->channels[3].resets);
}

static void best1700_get_display_frame(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    visit_type_uint32(v, name, &MIBAND_BEST1700(obj)->display_frame, errp);
}

static bool best1700_get_ipc_reset(Object *obj, Error **errp)
{
    return false;
}

static void best1700_set_ipc_reset(Object *obj, bool value, Error **errp)
{
    if (value) {
        best1700_reset(MIBAND_BEST1700(obj));
    }
}

static void best1700_get_boot_vector(Object *obj, Visitor *v,
                                     const char *name, void *opaque, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t value = !strcmp(name, "boot-sp") ? s->boot_sp :
                     !strcmp(name, "boot-pc") ? s->boot_pc : s->boot_rom_size;
    visit_type_uint32(v, name, &value, errp);
}

static void best1700_set_boot_vector(Object *obj, Visitor *v,
                                     const char *name, void *opaque, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t value;
    if (s->workers_started) {
        error_setg(errp, "%s is startup-only", name);
        return;
    }
    visit_type_uint32(v, name, &value, errp);
    if (*errp) {
        return;
    }
    if (!strcmp(name, "boot-sp")) {
        s->boot_sp = value;
    } else if (!strcmp(name, "boot-pc")) {
        s->boot_pc = value;
    } else {
        s->boot_rom_size = value;
    }
}

static uint32_t *best1700_image_property(Best1700MachineState *s,
                                         const char *name)
{
    static const char * const prefixes[BEST1700_IMAGE_COUNT] = {
        "ap", "cp", "bth", "tee"
    };
    for (unsigned i = 0; i < BEST1700_IMAGE_COUNT; i++) {
        char property[32];
        g_snprintf(property, sizeof(property), "%s-flash-base", prefixes[i]);
        if (!strcmp(name, property)) {
            return &s->image_flash_base[i];
        }
        g_snprintf(property, sizeof(property), "%s-code-offset", prefixes[i]);
        if (!strcmp(name, property)) {
            return &s->image_code_offset[i];
        }
        g_snprintf(property, sizeof(property), "%s-entry", prefixes[i]);
        if (!strcmp(name, property)) {
            return &s->image_entry[i];
        }
    }
    if (!strcmp(name, "shared-base")) {
        return &s->shared_base;
    }
    if (!strcmp(name, "doorbell-base")) {
        return &s->doorbell_base;
    }
    if (!strcmp(name, "bth-nor-state-offset")) {
        return &s->bth_nor_state_offset;
    }
    if (!strcmp(name, "bth-nor-state-size")) {
        return &s->bth_nor_state_size;
    }
    return NULL;
}

static void best1700_get_image_property(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t *value = best1700_image_property(s, name);
    if (!value) {
        error_setg(errp, "unknown BEST1700 layout property %s", name);
        return;
    }
    visit_type_uint32(v, name, value, errp);
}

static void best1700_set_image_property(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    uint32_t *value = best1700_image_property(s, name);
    if (!value) {
        error_setg(errp, "unknown BEST1700 layout property %s", name);
        return;
    }
    if (s->workers_started) {
        error_setg(errp, "%s is startup-only", name);
        return;
    }
    visit_type_uint32(v, name, value, errp);
}

/* S5: a boot snapshot is refused (see hw/arm/s4_snapshot.c) while a fault-injection option holds state.  The generated tables would save
 * the counters, the hold bits and the hold timer, but no identity run covers them, so a snapshot of such a run is not offered.
 * Answers NULL when everything is at its default. */
static const char *best1700_s4_fault_check(void *opaque)
{
    Best1700MachineState *s = opaque;

    if (s->fa_adv.on) {
        return "H58 (OURS_BTC_ADV_STATUS / OURS_BTC_ADV_DELAY_MS) is armed";
    }
    if (s->fa_adv.timer && timer_pending(s->fa_adv.timer)) {
        return "H58 hold timer is pending";
    }
    if (s->btc_ipc.rx_hold[0] || s->btc_ipc.rx_hold[1]) {
        return "a BTC->CP receive hold (H58) is in force";
    }
    if (s->flash_controller.nor_fail.enabled || s->bth_flash_controller.nor_fail.enabled) {
        return "H59 (OURS_NOR_FAIL) is armed";
    }
    return NULL;
}

static void best1700_machine_done(Notifier *notifier, void *data)
{
    Best1700MachineState *s = container_of(notifier, Best1700MachineState,
                                          machine_done);
    /* The default bus resets NVIC after CPU reset callbacks.  Install the
     * application handoff after that reset so ITNS is not overwritten. */
    for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
        qemu_register_reset(best1700_core_reset, &s->core[i]);
    }
    if (s->btc_real_boot) {
        qemu_register_reset(best1700_core_reset, &s->btc_core);
    }
    /* S4 (EMU-ONLY, off unless OURS_S4 is set): boot-snapshot section */
    s4_register_machine_objects(s, sizeof(*s), s->panel, s->display_bridge, best1700_s4_fault_check, s);
}

static void best1700_nor_changed(void *opaque, uint64_t offset, uint64_t length)
{
    Best1700Core *core = opaque;
    const uint8_t *backing = memory_region_get_ram_ptr(&core->flash);
    uint8_t page[4096];

    g_assert(offset <= BEST1700_FLASH_SIZE &&
             length <= BEST1700_FLASH_SIZE - offset);
    if (core->nor_store) {
        uint64_t first = MAX(offset, core->nor_store_offset);
        uint64_t last = MIN(offset + length,
                           (uint64_t)core->nor_store_offset + core->nor_store_size);
        if (first < last) {
            /* The existing append store locks, checksums and durably syncs
             * each committed operation. Only the configured data window is
             * persisted; a store can never replay over the input program. */
            miband_store_append(core->nor_store, MB_STORE_NOR,
                first - core->nor_store_offset, backing + first, last - first);
        }
    }
    /* The die has already committed program/erase to its borrowed backing.
     * Re-publish through the ROM write API to dirty pages and invalidate
     * translated instructions in every alias. This is an internal die update,
     * so use its backing address space, regardless of the CPU MPC partition.
     * Use a separate bounded buffer because write_rom uses memcpy internally. */
    while (length) {
        size_t count = MIN(length, sizeof(page));
        memcpy(page, backing + offset, count);
        address_space_write_rom(&core->flash_storage_as, offset,
                                 MEMTXATTRS_UNSPECIFIED, page, count);
        offset += count;
        length -= count;
    }
}

static char *best1700_get_bth_nor_state(Object *obj, Error **errp)
{
    return g_strdup(MIBAND_BEST1700(obj)->bth_nor_state);
}

static void best1700_set_bth_nor_state(Object *obj, const char *value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "bth-nor-state is startup-only");
        return;
    }
    g_free(s->bth_nor_state);
    s->bth_nor_state = g_strdup(value);
}

static void best1700_restore_bth_nor(void *opaque, unsigned type,
                                    unsigned address, const uint8_t *data,
                                    unsigned size)
{
    Best1700Core *core = opaque;
    if (type != MB_STORE_NOR || address > core->nor_store_size ||
        size > core->nor_store_size - address) {
        error_report("BTH NOR store contains a non-NOR or out-of-range record");
        exit(EXIT_FAILURE);
    }
    memcpy((uint8_t *)memory_region_get_ram_ptr(&core->flash) +
           core->nor_store_offset + address, data, size);
    memory_region_set_dirty(&core->flash, core->nor_store_offset + address, size);
}

static void best1700_open_bth_nor(Best1700MachineState *s)
{
    Best1700Core *core = &s->core[2];
    uint32_t offset = s->bth_nor_state_offset, size = s->bth_nor_state_size;
    g_autofree char *image = NULL;
    gsize image_size = 0, digest_size = 32;
    uint8_t digest[32], geometry[8];
    if (!s->bth_nor_state || !*s->bth_nor_state) {
        if (offset || size) {
            error_report("BTH NOR geometry requires bth-nor-state");
            exit(EXIT_FAILURE);
        }
        return;
    }
    if (!s->bth_image || !size || ((offset | size) & 4095) ||
        offset >= BEST1700_FLASH_SIZE || size > BEST1700_FLASH_SIZE - offset ||
        !g_file_get_contents(s->bth_image, &image, &image_size, NULL) ||
        offset < (uint64_t)s->image_code_offset[2] + image_size) {
        error_report("invalid BTH NOR state geometry or overlap with firmware image");
        exit(EXIT_FAILURE);
    }
    s4_note_image("bth-image", image, image_size);   /* S5: same bytes as the core's image load */
    s4_note_file("bth-nor-state", s->bth_nor_state);   /* S5: the persistent store file is read by the call below */
    /* Bind both source firmware and layout. The domain terminator is part of
     * the digest; this formula is also used by stopped-instance tooling. */
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    static const char domain[] = "best1700-bth-nor-v1";
    stl_le_p(geometry, offset);
    stl_le_p(geometry + 4, size);
    g_checksum_update(sum, (const guchar *)domain, sizeof(domain));
    g_checksum_update(sum, (const guchar *)image, image_size);
    g_checksum_update(sum, geometry, sizeof(geometry));
    g_checksum_get_digest(sum, digest, &digest_size);
    g_checksum_free(sum);
    core->nor_store_offset = offset;
    core->nor_store_size = size;
    core->nor_store = miband_store_open_geometry(s->bth_nor_state, digest,
        (const uint8_t *)memory_region_get_ram_ptr(&core->flash) + offset,
        size, 0, 0, best1700_restore_bth_nor, core);
}

static void best1700_btc_alias(Best1700MachineState *s, MemoryRegion *view,
                                MemoryRegion *space, MemoryRegion *storage,
                                hwaddr base, const char *name)
{
    memory_region_init_alias(view, OBJECT(s), name, storage, 0,
                              memory_region_size(storage));
    memory_region_add_subregion(space, base, view);
}

static void best1700_btc_refresh_wake(Best1700MachineState *s)
{
    /* The established always-on source aggregates IPC requests and the
     * LPO deadline. This is a functional route, not a pin timing model. */
    bool timer_wake = s->btc_baseband.sleep_state ==
                     BEST1700_BTC_NEEDS_CORRECTION ||
                     s->btc_baseband.sleep_state == BEST1700_BTC_CORRECTING;

    best1700_btc_power_set_wake(&s->btc_power, s->btc_ipc_wake || timer_wake);
}

static void best1700_btc_mac_sleep(void *opaque, bool ready)
{
    Best1700MachineState *s = opaque;

    best1700_btc_cmu_set_mac_sleep(&s->btc_cmu, ready);
    best1700_btc_refresh_wake(s);
}

static void best1700_btc_ipc_wake(void *opaque, bool level)
{
    Best1700MachineState *s = opaque;

    s->btc_ipc_wake = level;
    best1700_btc_refresh_wake(s);
    best1700_btc_baseband_set_external_wake(&s->btc_baseband, level);
}

static void best1700_btc_power_sleep(void *opaque)
{
    Best1700MachineState *s = opaque;

    best1700_btc_power_request_sleep(&s->btc_power);
}

static void best1700_btc_power_changed(void *opaque, bool off)
{
    Best1700MachineState *s = opaque;
    bool held = off || best1700_btc_cmu_cpu_held(&s->btc_cmu);

    /* PSC gates the CPU and releases it through its real vector on wake.
     * SRAM, IPC latches, retention flags and LPO time belong to other domains. */
    best1700_peer_schedule(&s->btc_core, held, !off, s->btc_cmu.vtor);
}

static void best1700_btc_cpu_reset(void *opaque, bool asserted, uint32_t vtor)
{
    Best1700MachineState *s = opaque;

    best1700_peer_schedule(&s->btc_core,
        asserted || best1700_btc_power_is_off(&s->btc_power), true, vtor);
}

static void best1700_btc_cpu_reset_done(void *opaque)
{
    Best1700MachineState *s = opaque;

    /* NVIC reset discards its input state. Re-drive retained peripheral
     * levels without consuming any pending request or completion. */
    best1700_btc_ipc_refresh(&s->btc_ipc);
    best1700_btc_baseband_set_irq(&s->btc_baseband,
        qdev_get_gpio_in(DEVICE(&s->btc_core.cpu), 1));
    best1700_dma_set_irq(&s->btc_dma,
        qdev_get_gpio_in(DEVICE(&s->btc_core.cpu), 3));
    best1700_btc_cmu_set_irq(&s->btc_cmu,
        qdev_get_gpio_in(DEVICE(&s->btc_core.cpu), 6));
}

static void best1700_bth_audma_terminal(void *opaque, unsigned channel)
{
    Best1700MachineState *s = opaque;

    /* BTH AUDMA channels occupy capture source IDs 34..39. */
    best1700_btc_baseband_dma_terminal_source(&s->btc_baseband,
                                              channel + 34, true);
}

/* Diagnostic-only observation of the actual CP/BTC HCI boundary. Read RAM
 * directly: malformed descriptors must never trigger an MMIO read. Payloads
 * (which can contain keys) are deliberately not logged. */
static bool best1700_hci_trace_read(AddressSpace *as, uint32_t address,
                                  void *out, unsigned size)
{
    hwaddr offset, length = size;
    MemoryRegion *mr;
    bool ok = false;

    rcu_read_lock();
    mr = address_space_translate(as, address, &offset, &length, false,
                                 MEMTXATTRS_UNSPECIFIED);
    if (memory_region_is_ram(mr) && length >= size) {
        memcpy(out, memory_region_get_ram_ptr(mr) + offset, size);
        ok = true;
    }
    rcu_read_unlock();
    return ok;
}

/* FA (HARNESS ASSUMPTION H58): the RAM write counterpart of best1700_hci_trace_read, used only by the H58
 * status rewrite. RAM only: never ROM, never MMIO. */
static bool best1700_hci_trace_write(AddressSpace *as, uint32_t address,
                                     const void *in, unsigned size)
{
    hwaddr offset, length = size;
    MemoryRegion *mr;
    bool ok = false;

    rcu_read_lock();
    mr = address_space_translate(as, address, &offset, &length, true,
                                 MEMTXATTRS_UNSPECIFIED);
    if (memory_region_is_ram(mr) && !memory_region_is_rom(mr) && length >= size) {
        memcpy(memory_region_get_ram_ptr(mr) + offset, in, size);
        ok = true;
    }
    rcu_read_unlock();
    return ok;
}

/* The hold of a delayed completion ends here, after delay_ms of virtual time. The hold itself is the
 * lane-0 bit of the SYS side's rx_hold in the IPC device (there is no separate flag): if a machine reset
 * cleared it first (best1700_btc_ipc_reset clears every rx_hold, best1700_fa_adv_reset stops this timer),
 * there is nothing to release and nothing is logged. */
static void best1700_fa_adv_release(void *opaque)
{
    Best1700MachineState *s = opaque;

    if (!best1700_btc_ipc_is_held(&s->btc_ipc, BEST1700_BTC_IPC_SYS, 0)) {
        return;
    }
    error_report("best1700 FA-ADV (HARNESS ASSUMPTION H58): t=%" PRId64
                 "ms virtual: BTC->CP lane 0 released (0x2039 completion delivered)",
                 qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    best1700_btc_ipc_set_hold(&s->btc_ipc, BEST1700_BTC_IPC_SYS, 0, false);
}

/* Machine reset (called from best1700_reset, next to best1700_btc_ipc_reset, which clears the IPC hold):
 * a delayed hold in flight is dropped (its timer is stopped), the enable-command memory is forgotten
 * (cmd_enable = -1) and the completion counter restarts, so FIRST_ONLY means "the first 0x2039 completion
 * since the machine (re)started". Does nothing when the option is not armed. */
static void best1700_fa_adv_reset(Best1700MachineState *s)
{
    if (!s->fa_adv.on) {
        return;
    }
    if (s->fa_adv.timer) {
        timer_del(s->fa_adv.timer);
    }
    s->fa_adv.seen = 0;
    s->fa_adv.cmd_enable = -1;
}

/* ours (test only, off by default): OURS_BTC_ADV_CMD_DELAY_MS=<1..60000> keeps the first
 * 0x2039 command with enable=1 of every machine start from the controller for that long (CP->BTC mailbox channel 0, with every
 * command behind it). The wake input still sees the request. File scope: the machine struct's layout is pinned by the
 * snapshot tables. Not saved in a snapshot. */
static struct {
    uint32_t delay_ms;
    bool done;
    QEMUTimer *timer;
} adv_cmd;

/* OURS_BTC_ADV_CMD_DELAY_MS: the held command is delivered. */
static void ours_adv_cmd_release(void *opaque)
{
    Best1700MachineState *s = opaque;

    if (!best1700_btc_ipc_is_held(&s->btc_ipc, BEST1700_BTC_IPC_BTC_SYS, 0)) {
        return;
    }
    error_report("ours-advcmd (TEST SWITCH): t=%" PRId64 " ns: the 0x2039 enable command is delivered",
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    best1700_btc_ipc_set_hold(&s->btc_ipc, BEST1700_BTC_IPC_BTC_SYS, 0, false);
}

static void ours_adv_cmd_reset(void)
{
    if (adv_cmd.timer) {
        timer_del(adv_cmd.timer);   /* the hold bit itself is cleared by the IPC reset */
        adv_cmd.done = false;
    }
}

/* FA-PARSE-BEGIN (libc only, so a host test can compile exactly the lines between the
 * markers; the arming rule these functions implement is the comment above best1700_fa_adv_scan)
 * best1700_fa_adv_parse: parses the three H58 variables. Returns NULL on success, else a static error text.
 * On success *armed says whether the option is armed; the other outputs are valid only when it is.
 * The two classifiers decide, from the descriptor length and the first bytes of the payload (only the first
 * min(length, 7) bytes of h are valid, so no byte is read before the length test that makes it valid),
 * whether a packet is the LE Set Extended Advertising Enable (0x2039) command or its Command Complete. */
static const char *best1700_fa_adv_parse(const char *st, const char *dl, const char *fo,
                                         bool *armed, bool *status_set, uint8_t *status,
                                         uint32_t *delay_ms, bool *first_only)
{
    char *end;
    unsigned long v;

    *armed = false;
    *status_set = false;
    *status = 0;
    *delay_ms = 0;
    *first_only = false;
    if (st && *st) {
        const char *p = st;
        unsigned digits = 0;

        v = 0;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            p += 2;
        }
        while (isxdigit((unsigned char)*p)) {
            if (++digits > 2) {
                break;
            }
            v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : (*p | 0x20) - 'a' + 10);
            p++;
        }
        if (digits < 1 || digits > 2 || *p) {
            return "OURS_BTC_ADV_STATUS: expected one or two hex digits (00..ff, optional 0x prefix), or leave it unset or empty";
        }
        *status_set = true;
        *status = (uint8_t)v;
    }
    if (dl && *dl) {
        errno = 0;
        v = strtoul(dl, &end, 10);
        if (!isdigit((unsigned char)dl[0]) || errno || end == dl || *end || v > 0xfffffffful) {
            return "OURS_BTC_ADV_DELAY_MS: expected a decimal number of ms (digits only, 0..4294967295), or leave it unset, empty or 0";
        }
        *delay_ms = (uint32_t)v;
    }
    *first_only = fo && fo[0] == '1';
    *armed = *status_set || *delay_ms != 0;
    return NULL;
}

/* CP->BTC: HCI command packet (type 1), opcode 0x2039, whole packet at least 8 bytes (type, opcode, plen, enable,
 * and the first parameter bytes of the set list). h[0..2] are read only after length >= 8. */
static bool best1700_fa_adv_is_enable_cmd(const uint8_t *h, uint32_t length)
{
    return length >= 8 && h[0] == 1 && (unsigned)(h[1] | (h[2] << 8)) == 0x2039;
}

/* BTC->CP: HCI event packet (type 4), Command Complete (event 14), opcode 0x2039, at least 7 bytes (type, event,
 * plen, num packets, opcode, status). h[0], h[1], h[4], h[5] are read only after length >= 7. */
static bool best1700_fa_adv_is_enable_complete(const uint8_t *h, uint32_t length)
{
    return length >= 7 && h[0] == 4 && h[1] == 14 && (unsigned)(h[4] | (h[5] << 8)) == 0x2039;
}
/* FA-PARSE-END */

/* FA (HARNESS ASSUMPTION H58, off by default; env OURS_BTC_ADV_STATUS / OURS_BTC_ADV_DELAY_MS /
 * OURS_BTC_ADV_FIRST_ONLY): the controller here is the real BTC firmware running on the emulated BTC core;
 * its HCI replies are descriptors in RAM plus a doorbell on IPC lane 0. These options act on that boundary,
 * not on the firmware: they rewrite the status byte of the LE Set Extended Advertising Enable (0x2039)
 * Command Complete event in RAM before the CP can see it, and/or hold the BTC->CP lane-0 receive
 * notification for a virtual-clock delay. Not established: that a real controller can answer a valid
 * enable with 0x0c, or how late its answer can be. With the env unset none of this code runs.
 *
 * THE RULES (this is the one place; the harness register entry H58 points here; the parser is
 * parsed by best1700_fa_adv_parse above, which is libc only):
 * Arming:
 *   OURS_BTC_ADV_STATUS    unset or empty = off. Non-empty = armed: exactly one or two hex digits with an optional
 *                          0x or 0X prefix (c, 0c, 0C, 0x0c), value 0..0xff. Anything else is an error and the
 *                          process exits: three or more digits ("000c"), a sign, a space, a trailing character,
 *                          a bare "0x" (never a silent 00).
 *   OURS_BTC_ADV_DELAY_MS  unset, empty or "0" = no delay, and it does not arm by itself. Non-empty: digits only
 *                          (leading zeros allowed), 0..4294967295; a value > 0 = armed with that virtual-clock
 *                          delay in ms; anything else (sign, space, suffix, overflow) is an error.
 *   OURS_BTC_ADV_FIRST_ONLY a modifier only, it never arms: it is ON when the FIRST CHARACTER is '1' ("1", but
 *                          also "10" and "1abc"), OFF for unset, empty, "0" and every other first character
 *                          (no error). ON limits the options to the first 0x2039 completion.
 *   Armed = (STATUS non-empty) or (DELAY_MS > 0). Only then are the banner line printed and the
 *   MIBAND_HCI_MAILBOX_TRACE requirement checked; when not armed nothing is printed and no code runs.
 * Which completion: the last CP->BTC 0x2039 command's enable byte is remembered (cmd_enable). A 0x2039
 *   Command Complete is treated as an advertising-ENABLE completion unless that remembered byte is 0 (a
 *   disable). This includes the case that no 0x2039 command has been seen at all (cmd_enable = -1: after
 *   arming, or after a machine reset; the observer only sees descriptors it walks, so a command issued
 *   before the observer ran, or one not walked, leaves the memory at -1): then the completion is rewritten
 *   or held too. FIRST_ONLY counts the completions that pass this test.
 * Hold: at most one hold at a time, the lane-0 bit of the BTC->CP receive notification of the SYS side;
 *   every other lane-0 message BTC->CP is held with it, and a completion seen while a hold is in force is
 *   passed through untouched and not counted. The hold ends when the virtual-clock timer fires, or at a
 *   machine reset (best1700_fa_adv_reset stops the timer; the IPC reset clears the hold).
 * Called for every descriptor the HCI observer walks. May rewrite the status byte and start a hold. */
static void best1700_fa_adv_scan(Best1700MachineState *s, Best1700BtcIpcSide side,
                                 AddressSpace *as, uint32_t payload,
                                 uint32_t length, uint8_t *header)
{
    if (side == BEST1700_BTC_IPC_SYS) {
        /* CP->BTC command: remember the enable byte of the last 0x2039 (type 1, opcode, plen, enable, ...). */
        if (best1700_fa_adv_is_enable_cmd(header, length)) {
            uint8_t en;

            if (best1700_hci_trace_read(as, payload + 4, &en, 1)) {
                s->fa_adv.cmd_enable = en;
            }
        }
        return;
    }
    if (!best1700_fa_adv_is_enable_complete(header, length)) {
        return;
    }
    if (s->fa_adv.cmd_enable == 0) {
        return;                 /* completion of a disable: not an advertising-enable */
    }
    if (best1700_btc_ipc_is_held(&s->btc_ipc, BEST1700_BTC_IPC_SYS, 0)) {
        return;                 /* the same node walked again while it is held */
    }
    s->fa_adv.seen++;
    if (s->fa_adv.first_only && s->fa_adv.seen > 1) {
        return;
    }
    if (s->fa_adv.status_set) {
        uint8_t old = header[6];

        if (best1700_hci_trace_write(as, payload + 6, &s->fa_adv.status, 1)) {
            header[6] = s->fa_adv.status;
            error_report("best1700 FA-ADV (HARNESS ASSUMPTION H58): t=%" PRId64
                         "ms virtual: 0x2039 completion #%u status %02x -> %02x",
                         qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), s->fa_adv.seen,
                         old, s->fa_adv.status);
        } else {
            error_report("best1700 FA-ADV (HARNESS ASSUMPTION H58): status rewrite failed (payload %08x not RAM)", payload);
        }
    }
    if (s->fa_adv.delay_ms) {
        best1700_btc_ipc_set_hold(&s->btc_ipc, BEST1700_BTC_IPC_SYS, 0, true);
        timer_mod(s->fa_adv.timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + s->fa_adv.delay_ms);
        error_report("best1700 FA-ADV (HARNESS ASSUMPTION H58): t=%" PRId64
                     "ms virtual: 0x2039 completion #%u held %u ms (BTC->CP lane 0, "
                     "every other lane-0 message is held with it)",
                     qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), s->fa_adv.seen,
                     s->fa_adv.delay_ms);
    }
}

static void best1700_hci_observe(void *opaque, Best1700BtcIpcSide side,
                                unsigned lane)
{
    Best1700MachineState *s = opaque;
    AddressSpace *as = &s->core[1].address_space;
    uint8_t *ram = memory_region_get_ram_ptr(&s->btc_ram);
    uint8_t word[4], descriptor[16], header[7];
    uint32_t node;

    if (lane != 0 || (side != BEST1700_BTC_IPC_SYS &&
                      side != BEST1700_BTC_IPC_BTC_SYS)) {
        return;
    }
    node = ldl_le_p(ram + s->hci_trace_table_offset +
                    (side == BEST1700_BTC_IPC_SYS ? 4 : 0));
    if (side == BEST1700_BTC_IPC_SYS) {
        if (!best1700_hci_trace_read(as, node, word, sizeof(word))) {
            error_report("best1700 HCI trace: unreadable CP list head");
            return;
        }
        node = ldl_le_p(word);
    }
    for (unsigned count = 0; node && count < 16; count++) {
        uint32_t length, payload;
        if (!best1700_hci_trace_read(as, node, descriptor, sizeof(descriptor))) {
            error_report("best1700 HCI trace: unreadable descriptor %08x", node);
            return;
        }
        length = ldl_le_p(descriptor + 8);
        payload = ldl_le_p(descriptor + 12);
        if (!length || !best1700_hci_trace_read(as, payload, header,
                                               MIN(length, sizeof(header)))) {
            error_report("best1700 HCI trace: unreadable header %08x", payload);
            return;
        }
        if (s->fa_adv.on) {
            best1700_fa_adv_scan(s, side, as, payload, length, header);
        }
        if (adv_cmd.delay_ms && !adv_cmd.done && side == BEST1700_BTC_IPC_SYS &&
            best1700_fa_adv_is_enable_cmd(header, length) && header[4] == 1) {
            adv_cmd.done = true;
            best1700_btc_ipc_set_hold(&s->btc_ipc, BEST1700_BTC_IPC_BTC_SYS, 0, true);
            timer_mod(adv_cmd.timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + adv_cmd.delay_ms);
            error_report("ours-advcmd (TEST SWITCH): t=%" PRId64 " ns: the first 0x2039 enable command is held %u ms",
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), adv_cmd.delay_ms);
        }
        if (getenv("OURS_HCI_BYTES")) {
            /* evidence dump: direction, total length, all payload bytes (cap 600) */
            uint8_t full[600];
            unsigned n = MIN(length, sizeof(full));

            if (best1700_hci_trace_read(as, payload, full, n)) {
                GString *hex = g_string_new(NULL);

                for (unsigned i = 0; i < n; i++) {
                    g_string_append_printf(hex, "%02x", full[i]);
                }
                error_report("HCIBYTES\t%s\t%u\t%s",
                             side == BEST1700_BTC_IPC_SYS ? "host->ctrl" : "ctrl->host",
                             length, hex->str);
                g_string_free(hex, true);
            }
        }
        if (header[0] == 1 && length >= 4) {
            error_report("best1700 HCI CP->BTC command=%04x length=%u",
                          lduw_le_p(header + 1), length);
        } else if (header[0] == 4 && length >= 3) {
            if (header[1] == 14 && length >= 7) {
                error_report("best1700 HCI BTC->CP complete=%04x return0=%02x",
                              lduw_le_p(header + 4), header[6]);
            } else {
                error_report("best1700 HCI BTC->CP event=%02x length=%u",
                              header[1], length);
            }
        } else {
            error_report("best1700 HCI side=%u type=%02x length=%u",
                          side, header[0], length);
        }
        node = ldl_le_p(descriptor);
    }
}

/* ours (HARNESS): BTH GPDMA peripheral-to-memory: the I2C DATA_CMD of a BTH controller is ready when its RX FIFO holds the block. */
static bool ours_bth_gpdma_periph_ready(void *opaque, uint32_t source, unsigned beats)
{
    Best1700MachineState *s = opaque;
    static const hwaddr base[BEST1700_I2C_COUNT] = {
        0x50006000, 0x50007000, 0x50008000, 0x5000a000, 0x5000d000,
    };

    if (source == OURS_CODEC_BASE + OURS_CODEC_PORT2) {
        return ours_codec_ready(beats);
    }
    for (unsigned i = 0; i < BEST1700_I2C_COUNT; i++) {
        if (source == base[i] + 0x10) {
            return s->bth_i2c[i].rx_count >= beats;
        }
    }
    return false;
}

static void best1700_bth_gpdma_terminal(void *opaque, unsigned channel)
{
    Best1700MachineState *s = opaque;

    if (channel >= 4) {   /* H104 */
        return;
    }
    /* BTH GPDMA channels occupy capture source IDs 28..31. */
    best1700_btc_baseband_dma_terminal_source(&s->btc_baseband,
                                              channel + 28, true);
}

/* ours: fan one IRQ line out to two sinks with the QEMU split-irq device. */
static qemu_irq ours_irq_fanout(qemu_irq a, qemu_irq b)
{
    DeviceState *d = qdev_new(TYPE_SPLIT_IRQ);

    qdev_prop_set_uint32(d, "num-lines", 2);
    qdev_realize_and_unref(d, NULL, &error_fatal);
    qdev_connect_gpio_out(d, 0, a);
    qdev_connect_gpio_out(d, 1, b);
    return qdev_get_gpio_in(d, 0);
}

static void best1700_init_btc(Best1700MachineState *s)
{
    Best1700Core *btc = &s->btc_core;
    DeviceState *device;
    Best1700AonEndpoint endpoint;

    btc->name = "btc";
    btc->real_btc = true;
    memory_region_init(&btc->space, OBJECT(s), "best1700.btc", UINT64_MAX);
    address_space_init(&btc->address_space, &btc->space,
                         "best1700.btc.address-space");
    /* The controller follows peer-owned message pointers in the existing
     * inter-core shared window. The IPC device itself never consumes them. */
    best1700_btc_alias(s, &btc->shared, &btc->space, &s->shared_storage,
                        BEST1700_SHARED_BASE, "best1700.btc.shared");
    memory_region_init_ram(&s->btc_ram, NULL, "best1700.btc-private",
                            0x18000, &error_fatal);
    memory_region_init_ram(&s->btc_exchange, NULL, "best1700.btc-exchange",
                            0x1c000, &error_fatal);
    best1700_btc_cmu_init(&s->btc_cmu, OBJECT(s), s->btc_cal_ref_hz,
                           s->btc_lpo_hz);
    best1700_btc_aon_init(&s->btc_aon, OBJECT(s));
    best1700_btc_power_init(&s->btc_power, OBJECT(s));
    best1700_btc_cpudump_init(&s->btc_cpudump, OBJECT(s),
                                s->btc_cpudump_sample_ns);
    best1700_btc_gpio_init(&s->btc_gpio, OBJECT(s));
    best1700_btc_modem_init(&s->btc_modem, OBJECT(s));
    best1700_btc_baseband_init(&s->btc_baseband, OBJECT(s), s->btc_lpo_hz,
                               s->btc_correction_ns);
    best1700_btc_baseband_connect_exchange(&s->btc_baseband, &s->btc_exchange);
    best1700_btc_baseband_connect_sleep(&s->btc_baseband, s,
                                       best1700_btc_mac_sleep);
    best1700_btc_ipc_init(&s->btc_ipc, OBJECT(s));
    const char *trace_table = getenv("MIBAND_HCI_MAILBOX_TRACE");
    if (trace_table) {
        char *end;
        errno = 0;
        uint64_t address = strtoull(trace_table, &end, 0);
        /* The table address belongs to the firmware, supplied explicitly by
         * the diagnostic caller. Only the physical SRAM window is hardware. */
        if (errno || end == trace_table || *end || (address & 3) ||
            address < 0x68000000 ||
            address - 0x68000000 > memory_region_size(&s->btc_ram) - 8) {
            error_report("HCI mailbox trace requires a table address within BTC SRAM");
            exit(1);
        }
        s->hci_trace_table_offset = address - 0x68000000;
        s->btc_ipc.observe = best1700_hci_observe;
        s->btc_ipc.observe_opaque = s;
    }
    {   /* FA (HARNESS ASSUMPTION H58): armed only by a non-empty STATUS or a DELAY_MS > 0 (rule at best1700_fa_adv_scan) */
        bool armed, status_set, first_only;
        uint8_t status;
        uint32_t delay_ms;
        const char *perr = best1700_fa_adv_parse(getenv("OURS_BTC_ADV_STATUS"),
                                                 getenv("OURS_BTC_ADV_DELAY_MS"),
                                                 getenv("OURS_BTC_ADV_FIRST_ONLY"),
                                                 &armed, &status_set, &status,
                                                 &delay_ms, &first_only);

        if (perr) {
            error_report("%s", perr);
            exit(1);
        }
        if (armed) {
            if (!trace_table) {
                error_report("OURS_BTC_ADV_STATUS/DELAY_MS need the HCI mailbox table (MIBAND_HCI_MAILBOX_TRACE)");
                exit(1);
            }
            s->fa_adv.on = true;
            s->fa_adv.cmd_enable = -1;
            s->fa_adv.first_only = first_only;
            s->fa_adv.status_set = status_set;
            s->fa_adv.status = status;
            s->fa_adv.delay_ms = delay_ms;
            if (s->fa_adv.delay_ms) {
                s->fa_adv.timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                               best1700_fa_adv_release, s);
            }
            error_report("best1700 FA-ADV (HARNESS ASSUMPTION H58): LE advertising-enable (0x2039) completion: status=%s%02x delay=%u ms first_only=%d",
                         s->fa_adv.status_set ? "" : "(unchanged) ", s->fa_adv.status,
                         s->fa_adv.delay_ms, s->fa_adv.first_only);
        }
    }
    {   /* OURS_BTC_ADV_CMD_DELAY_MS (test switch, see adv_cmd) */
        const char *e = getenv("OURS_BTC_ADV_CMD_DELAY_MS");
        char *q = NULL;
        unsigned long v = e && *e ? strtoul(e, &q, 10) : 0;

        if (e && *e && (*q || v > 60000 || e[0] < '0' || e[0] > '9')) {
            error_report("OURS_BTC_ADV_CMD_DELAY_MS: expected 0..60000");
            exit(1);
        }
        if (v && !trace_table) {
            error_report("OURS_BTC_ADV_CMD_DELAY_MS needs the HCI mailbox table (MIBAND_HCI_MAILBOX_TRACE)");
            exit(1);
        }
        adv_cmd.delay_ms = v;
        if (v) {
            adv_cmd.timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, ours_adv_cmd_release, s);
            error_report("ours-advcmd (TEST SWITCH): the first 0x2039 enable command of every start is held %lu ms", v);
        }
    }
    best1700_dma_init(&s->btc_dma, OBJECT(s), "best1700.btc-dma", 8,
                       &btc->address_space);
    best1700_dma_connect_terminal(&s->btc_dma, &s->btc_baseband,
                                  best1700_btc_baseband_dma_terminal);
    best1700_uart_init(&s->btc_uart, OBJECT(s), "btc-uart", 0x1000, NULL);
    best1700_uart_set_chardev(&s->btc_uart, serial_hd(4));
    endpoint = best1700_btc_cmu_endpoint(&s->btc_cmu);
    for (unsigned i = 0; i < G_N_ELEMENTS(s->btc_view); i++) {
        Best1700BtcView *view = &s->btc_view[i];
        Best1700Core *core = i < BEST1700_CORE_COUNT ? &s->core[i] : btc;
        g_autofree char *prefix = g_strdup_printf("best1700.%s.btc", core->name);
        g_autofree char *ram = g_strdup_printf("%s.ram", prefix);
        g_autofree char *ramrun = g_strdup_printf("%s.ramrun", prefix);
        g_autofree char *ramrun_x = g_strdup_printf("%s.ramrun-x", prefix);
        g_autofree char *exchange = g_strdup_printf("%s.exchange", prefix);
        g_autofree char *cmu = g_strdup_printf("%s.cmu", prefix);
        g_autofree char *uart = g_strdup_printf("%s.uart", prefix);
        g_autofree char *retention = g_strdup_printf("%s.retention", prefix);
        g_autofree char *cpudump = g_strdup_printf("%s.cpudump", prefix);
        g_autofree char *gpio = g_strdup_printf("%s.gpio", prefix);
        g_autofree char *modem = g_strdup_printf("%s.modem", prefix);
        g_autofree char *baseband = g_strdup_printf("%s.baseband", prefix);
        g_autofree char *dma = g_strdup_printf("%s.dma", prefix);

        best1700_btc_alias(s, &view->ram, &core->space, &s->btc_ram,
                            0x68000000, ram);
        best1700_btc_alias(s, &view->ramrun[0], &core->space, &s->bth.btc_ram,
                            0x68400000, ramrun);
        best1700_btc_alias(s, &view->ramrun[1], &core->space, &s->bth.btc_ram,
                            0x60400000, ramrun_x);
        best1700_btc_alias(s, &view->exchange, &core->space, &s->btc_exchange,
                            0x6d020000, exchange);
        best1700_btc_alias(s, &view->cmu, &core->space, &s->btc_cmu.iomem,
                            BEST1700_BTC_CMU_BASE, cmu);
        best1700_btc_alias(s, &view->uart, &core->space, &s->btc_uart.region,
                            0x6e000000, uart);
        best1700_btc_alias(s, &view->retention, &core->space, &s->btc_aon.iomem,
                            BEST1700_BTC_AON_BASE, retention);
        memory_region_init_alias(&view->power, OBJECT(s), "best1700.btc-power",
                                  &s->btc_power.iomem, 0, 0x1000);
        memory_region_add_subregion_overlap(&core->space, BEST1700_AON_PSC_BASE,
                                             &view->power, 5);
        best1700_btc_alias(s, &view->cpudump, &core->space, &s->btc_cpudump.iomem,
                            BEST1700_BTC_CPUDUMP_BASE, cpudump);
        best1700_btc_alias(s, &view->gpio, &core->space, &s->btc_gpio.iomem,
                            BEST1700_BTC_GPIO_BASE, gpio);
        best1700_btc_alias(s, &view->modem, &core->space, &s->btc_modem.iomem,
                            0x6e050000, modem);
        best1700_btc_alias(s, &view->baseband, &core->space, &s->btc_baseband.iomem,
                            0x6d040000, baseband);
        best1700_btc_alias(s, &view->dma, &core->space, &s->btc_dma.iomem,
                            0x6d010000, dma);
        static const hwaddr ipc_base[BEST1700_BTC_IPC_BANKS] = {
            [BEST1700_BTC_IPC_BANK_SYS] = BEST1700_SYSCTRL_BASE,
            [BEST1700_BTC_IPC_BANK_BTC] = BEST1700_BTC_CMU_BASE,
            [BEST1700_BTC_IPC_BANK_BTH] = 0x50000000,
        };
        for (unsigned bank = 0; bank < BEST1700_BTC_IPC_BANKS; bank++) {
            g_autofree char *ipc = g_strdup_printf("%s.ipc%u", prefix, bank);

            memory_region_init_alias(&view->ipc[bank], OBJECT(s), ipc,
                &s->btc_ipc.bank[bank], 0, BEST1700_BTC_IPC_BANK_SIZE);
            memory_region_add_subregion_overlap(&core->space, ipc_base[bank],
                                                 &view->ipc[bank], 5);
        }
        if (i < BEST1700_CORE_COUNT) {
            best1700_aon_connect_endpoint(&core->aon_cmu, &endpoint);
        } else {
            best1700_btc_alias(s, &view->aon, &core->space,
                                &s->core[0].aon_cmu.region,
                                BEST1700_AON_CMU_BASE, "best1700.btc.aon");
        }
    }
    /* HARNESS ASSUMPTION: read-back stubs for unmodelled controller-side blocks.  The user lists them:
     * OURS_REGSTUB_BTC="base:size,..." when set, otherwise the firmware profile key btc.regstub. */
    if (getenv("OURS_REGSTUB_BTC") && *getenv("OURS_REGSTUB_BTC")) {
        ours_regstub_create_from_env("OURS_REGSTUB_BTC", &btc->space);
    } else {
        ours_regstub_create_from_profile("btc.regstub", &btc->space);
    }
    if (s->bth_real_boot) {
        memory_region_init_alias(&s->bth_power_view[BEST1700_CORE_COUNT],
            OBJECT(s), "best1700.btc.bth-power", &s->bth_power.iomem, 0,
            BEST1700_AON_WINDOW_SIZE);
        memory_region_add_subregion_overlap(&btc->space, BEST1700_AON_PSC_BASE,
            &s->bth_power_view[BEST1700_CORE_COUNT], 6);
    }
    object_initialize_child(OBJECT(s), "btc-core", &btc->cpu, TYPE_ARMV7M);
    device = DEVICE(&btc->cpu);
    qdev_prop_set_uint32(device, "num-irq", 64);
    qdev_prop_set_string(device, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m33"));
    qdev_prop_set_bit(device, "start-powered-off", true);
    qdev_connect_clock_in(device, "cpuclk", s->sysclk);
    qdev_connect_clock_in(device, "refclk", s->refclk);
    object_property_set_link(OBJECT(&btc->cpu), "memory", OBJECT(&btc->space),
                             &error_fatal);
    sysbus_realize(SYS_BUS_DEVICE(&btc->cpu), &error_fatal);
    static const unsigned cp_rx[] = { 104, 105, 43, 119 };
    static const unsigned cp_done[] = { 102, 103, 29, 30 };
    static const unsigned btc_sys_rx[] = { 19, 18, 36, 37 };
    static const unsigned btc_sys_done[] = { 17, 16, 34, 35 };
    static const unsigned btc_bth_rx[] = { 14, 13, 23, 24 };
    static const unsigned btc_bth_done[] = { 12, 11, 21, 22 };

    /* HARNESS ASSUMPTION (model wiring, inferred): the IRQ numbers {104,105,43,119} / {102,103,29,30}
     * are wired to core 1 (CP) by default.  OURS_BTC_IPC_HOST=0 routes them to the AP (core 0). */
    const char *host_env = getenv("OURS_BTC_IPC_HOST");
    unsigned host_core = host_env ? (unsigned)strtoul(host_env, NULL, 0) : 1;

    /* OURS_BTC_IPC_HOST=2: fan the SYS-bank lines out to BOTH the AP (core 0) and
     * the second application core (core 1); each core's own NVIC enable then selects the consumer per phase
     * (the AP while its Bluetooth driver is open, the second core from its own IPC open).  HARNESS
     * ASSUMPTION: the hardware wiring is unknown. */
    bool ipc_both = host_core == 2;

    if (host_core > 1) {
        host_core = 1;
    }
    for (unsigned lane = 0; lane < BEST1700_BTC_IPC_LANES; lane++) {
        qemu_irq sys_rx, sys_done;

        if (ipc_both) {
            sys_rx = ours_irq_fanout(
                qdev_get_gpio_in(DEVICE(&s->core[0].cpu), cp_rx[lane]),
                qdev_get_gpio_in(DEVICE(&s->core[1].cpu), cp_rx[lane]));
            sys_done = ours_irq_fanout(
                qdev_get_gpio_in(DEVICE(&s->core[0].cpu), cp_done[lane]),
                qdev_get_gpio_in(DEVICE(&s->core[1].cpu), cp_done[lane]));
        } else {
            sys_rx = qdev_get_gpio_in(DEVICE(&s->core[host_core].cpu), cp_rx[lane]);
            sys_done = qdev_get_gpio_in(DEVICE(&s->core[host_core].cpu), cp_done[lane]);
        }
        best1700_btc_ipc_connect_irq(&s->btc_ipc,
            BEST1700_BTC_IPC_SYS, lane, sys_rx, sys_done);
        best1700_btc_ipc_connect_irq(&s->btc_ipc,
            BEST1700_BTC_IPC_BTC_SYS, lane,
            qdev_get_gpio_in(device, btc_sys_rx[lane]),
            qdev_get_gpio_in(device, btc_sys_done[lane]));
        best1700_btc_ipc_connect_irq(&s->btc_ipc,
            BEST1700_BTC_IPC_BTC_BTH, lane,
            qdev_get_gpio_in(device, btc_bth_rx[lane]),
            qdev_get_gpio_in(device, btc_bth_done[lane]));
    }
    best1700_dma_set_irq(&s->btc_dma, qdev_get_gpio_in(device, 3));
    best1700_btc_cmu_set_irq(&s->btc_cmu, qdev_get_gpio_in(device, 6));
    best1700_btc_baseband_set_irq(&s->btc_baseband,
                                 qdev_get_gpio_in(device, 1));
    best1700_uart_set_pc(&s->btc_uart, &btc->cpu.cpu->env.regs[15]);
    best1700_btc_cmu_set_pc(&s->btc_cmu, &btc->cpu.cpu->env.regs[15]);
    best1700_btc_cpudump_set_pc(&s->btc_cpudump,
                                &btc->cpu.cpu->env.regs[15]);
    /* CP copies the embedded controller image through the shared bus and
     * publishes its own vectors before releasing reset. No host loading or
     * instruction patching participates in this startup. */
    armv7m_load_kernel(btc->cpu.cpu, NULL, 0, 0);
    best1700_core_reset(btc);
    btc->peer_reset_opaque = s;
    btc->peer_reset_done = best1700_btc_cpu_reset_done;
    best1700_btc_cmu_connect_reset(&s->btc_cmu, s, best1700_btc_cpu_reset);
    best1700_btc_power_connect(&s->btc_power, s, best1700_btc_power_changed);
    best1700_btc_cmu_connect_sleep(&s->btc_cmu, s, best1700_btc_power_sleep);
    best1700_btc_ipc_connect_wake(&s->btc_ipc, s, best1700_btc_ipc_wake);
}

static void best1700_bth_spi_clock(void *opaque, unsigned index, uint32_t hz)
{
    Best1700MachineState *s = opaque;

    g_assert(index < G_N_ELEMENTS(s->bth_spi));
    best1700_spi_set_clock_hz(&s->bth_spi[index], hz);
}

static void best1700_bt_exit(Notifier *notifier, void *data)
{
    Best1700MachineState *s = container_of(notifier, Best1700MachineState, bt_exit);
    best1700_hci_router_close(s->hci_router);
}

static char *best1700_get_bt_backend(Object *obj, Error **errp)
{
    return g_strdup(MIBAND_BEST1700(obj)->hci_router ? "physical" : "disabled");
}

static char *best1700_get_bt_status(Object *obj, Error **errp)
{
    return best1700_hci_router_status(MIBAND_BEST1700(obj)->hci_router);
}

static char *best1700_get_bt_mailbox(Object *obj, Error **errp)
{
    return g_strdup(MIBAND_BEST1700(obj)->bt_mailbox ?: "");
}

static void best1700_set_bt_backend(Object *obj, const char *value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "bt-backend is startup-only");
        return;
    }
    g_free(s->bt_backend);
    s->bt_backend = g_strdup(value);
}

static void best1700_set_bt_mailbox(Object *obj, const char *value, Error **errp)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    if (s->workers_started) {
        error_setg(errp, "bt-mailbox is startup-only");
        return;
    }
    g_free(s->bt_mailbox);
    s->bt_mailbox = g_strdup(value);
}

typedef struct BthPeek {
    Best1700MachineState *s;
    hwaddr addr;
    QEMUTimer *timer;
} BthPeek;

/* HARNESS diagnostic (env OURS_BTH_PEEK="<hexaddr>@<virtual ms>,..."): read one word from the BTH core's own address space at the given
 * virtual times and print it. Read-only, off by default. */
static void best1700_bth_peek_fire(void *opaque)
{
    BthPeek *k = opaque;
    uint32_t v = 0;
    MemTxResult r = address_space_read(&k->s->core[2].address_space, k->addr, MEMTXATTRS_UNSPECIFIED, &v, 4);

    fprintf(stderr, "bthpeek: t=%lldms [0x%08x] = 0x%08x%s\n", (long long)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000),
            (unsigned)k->addr, le32_to_cpu(v), r == MEMTX_OK ? "" : " (read failed)");
}

static void best1700_bth_peek_install(Best1700MachineState *s)
{
    const char *e = getenv("OURS_BTH_PEEK");
    char *dup, *tok, *save;

    if (!e) {
        return;
    }
    dup = g_strdup(e);
    for (tok = strtok_r(dup, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *at = strchr(tok, '@');
        BthPeek *k;

        if (!at) {
            continue;
        }
        k = g_new0(BthPeek, 1);
        k->s = s;
        k->addr = strtoul(tok, NULL, 16);
        k->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, best1700_bth_peek_fire, k);
        timer_mod(k->timer, strtoul(at + 1, NULL, 10));
    }
    g_free(dup);
}

typedef struct ApDump {
    Best1700MachineState *s;
    hwaddr addr;
    unsigned len;
    QEMUTimer *timer;
} ApDump;

/* HARNESS diagnostic (env OURS_AP_DUMP="<hexaddr>:<hexlen>@<virtual ms>,..."): read len bytes (max 4096) from the AP core's own address space at the given
 * virtual times and print them as hex bytes plus an ASCII column. Read-only, off by default. */
static void best1700_ap_dump_fire(void *opaque)
{
    ApDump *k = opaque;
    uint8_t buf[4096];
    MemTxResult r = address_space_read(&k->s->core[0].address_space, k->addr, MEMTXATTRS_UNSPECIFIED, buf, k->len);

    fprintf(stderr, "apdump: t=%lldms [0x%08x] len=%u%s\n", (long long)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000),
            (unsigned)k->addr, k->len, r == MEMTX_OK ? "" : " (read failed)");
    if (r != MEMTX_OK) {
        return;
    }
    for (unsigned o = 0; o < k->len; o += 16) {
        unsigned n = k->len - o < 16 ? k->len - o : 16;
        fprintf(stderr, "apdump: %08x:", (unsigned)k->addr + o);
        for (unsigned i = 0; i < n; i++) {
            fprintf(stderr, " %02x", buf[o + i]);
        }
        fprintf(stderr, "  |");
        for (unsigned i = 0; i < n; i++) {
            fputc(buf[o + i] >= 0x20 && buf[o + i] < 0x7f ? buf[o + i] : '.', stderr);
        }
        fprintf(stderr, "|\n");
    }
}

static void best1700_ap_dump_install(Best1700MachineState *s)
{
    const char *e = getenv("OURS_AP_DUMP");
    char *dup, *tok, *save;

    if (!e) {
        return;
    }
    dup = g_strdup(e);
    for (tok = strtok_r(dup, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *at = strchr(tok, '@');
        char *colon = strchr(tok, ':');
        ApDump *k;

        if (!at || !colon || colon > at) {
            continue;
        }
        k = g_new0(ApDump, 1);
        k->s = s;
        k->addr = strtoul(tok, NULL, 16);
        k->len = strtoul(colon + 1, NULL, 16);
        if (k->len == 0 || k->len > 4096) {
            k->len = 64;
        }
        k->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, best1700_ap_dump_fire, k);
        timer_mod(k->timer, strtoul(at + 1, NULL, 10));
    }
    g_free(dup);
}

typedef struct ApSave {
    Best1700MachineState *s;
    hwaddr addr;
    unsigned len;
    char name[96];
    QEMUTimer *timer;
} ApSave;

/* HARNESS diagnostic (env OURS_AP_SAVE="<hexaddr>:<hexlen>@<virtual ms>=<file name>,..."; the name has no ',' or '=' and no '/' (a malformed entry, a '/' or more than 95 characters in the name, and a length of 0 or over 4 MiB are startup errors)): write that range of the AP
 * core's address space to the file (in the working directory) at the given virtual time. Read-only for the guest, off by default. Used to take a RAM range out
 * of a run (EMU-ONLY run output). */
static void best1700_ap_save_fire(void *opaque)
{
    ApSave *k = opaque;
    uint8_t *buf = g_malloc(k->len);
    MemTxResult r = address_space_read(&k->s->core[0].address_space, k->addr, MEMTXATTRS_UNSPECIFIED, buf, k->len);
    FILE *f = r == MEMTX_OK ? fopen(k->name, "wb") : NULL;

    if (f) {
        fwrite(buf, 1, k->len, f);
        fclose(f);
    }
    fprintf(stderr, "apsave: t=%lldms [0x%08x] len=%u file=%s %s\n", (long long)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000),
            (unsigned)k->addr, k->len, k->name, f ? "written" : "FAILED");
    g_free(buf);
}

static void best1700_ap_save_install(Best1700MachineState *s)
{
    const char *e = getenv("OURS_AP_SAVE");
    char *dup, *tok, *save;

    if (!e) {
        return;
    }
    dup = g_strdup(e);
    for (tok = strtok_r(dup, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *at = strchr(tok, '@');
        char *colon = strchr(tok, ':');
        char *eq = strchr(tok, '=');
        char *end;
        unsigned long addr, len, ms;
        ApSave *k;

        /* Every malformed entry is a startup error: a silently dropped entry would give a run that writes nothing. */
        if (!at || !colon || !eq || colon > at || at > eq || !eq[1]) {
            error_setg(&error_fatal, "OURS_AP_SAVE: malformed entry '%s'; the form is <hexaddr>:<hexlen>@<virtual ms>=<file name>", tok);
        }
        if (strchr(eq + 1, '/')) {
            /* A path would leave the working directory (or name a directory that does not exist): refuse at startup instead of dropping the entry. */
            error_setg(&error_fatal, "OURS_AP_SAVE: the file name in '%s' contains a '/'; give a plain file name, it is written in the working directory", tok);
        }
        if (strlen(eq + 1) >= sizeof(((ApSave *)0)->name)) {
            error_setg(&error_fatal, "OURS_AP_SAVE: the file name in '%s' is longer than %zu characters", tok, sizeof(((ApSave *)0)->name) - 1);
        }
        errno = 0;
        addr = strtoul(tok, &end, 16);
        if (errno || end == tok || end != colon) {
            error_setg(&error_fatal, "OURS_AP_SAVE: the address in '%s' is not a hex number", tok);
        }
        len = strtoul(colon + 1, &end, 16);
        if (errno || end == colon + 1 || end != at) {
            error_setg(&error_fatal, "OURS_AP_SAVE: the length in '%s' is not a hex number", tok);
        }
        if (len == 0 || len > 0x400000) {
            error_setg(&error_fatal, "OURS_AP_SAVE: the length in '%s' must be 1..0x400000 bytes", tok);
        }
        ms = strtoul(at + 1, &end, 10);
        if (errno || end == at + 1 || end != eq) {
            error_setg(&error_fatal, "OURS_AP_SAVE: the time in '%s' is not a decimal number of virtual milliseconds", tok);
        }
        k = g_new0(ApSave, 1);
        k->s = s;
        k->addr = addr;
        k->len = len;
        g_strlcpy(k->name, eq + 1, sizeof(k->name));
        k->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, best1700_ap_save_fire, k);
        timer_mod(k->timer, ms);
    }
    g_free(dup);
}

typedef struct ApFind {
    Best1700MachineState *s;
    char text[64];
    size_t tl;
    hwaddr start, end;
    QEMUTimer *timer;
} ApFind;

/* HARNESS diagnostic (env OURS_AP_FIND="<text>:<hexstart>:<hexend>@<virtual ms>,..."; text has no ':' , ',' or '@'): scan the AP core's address space in [start,end)
 * for the text at the given virtual time and print up to 20 hits, each with the address and 48 bytes of ASCII context. Read-only, off by default. */
static void best1700_ap_find_fire(void *opaque)
{
    ApFind *k = opaque;
    size_t tl = k->tl;
    uint8_t buf[4096 + 64];
    unsigned hits = 0;
    hwaddr a;

    fprintf(stderr, "apfind: t=%lldms '%s' in [0x%08x,0x%08x)\n", (long long)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000),
            k->text, (unsigned)k->start, (unsigned)k->end);
    for (a = k->start; a < k->end && hits < 20; a += 4096) {
        if (address_space_read(&k->s->core[0].address_space, a, MEMTXATTRS_UNSPECIFIED, buf, sizeof(buf)) != MEMTX_OK) {
            continue;
        }
        for (size_t i = 0; i + tl <= 4096 && hits < 20; i++) {
            if (buf[i] == (uint8_t)k->text[0] && memcmp(buf + i, k->text, tl) == 0) {
                fprintf(stderr, "apfind: hit 0x%08x |", (unsigned)(a + i));
                for (size_t j = 0; j < 48 && i + j < sizeof(buf); j++) {
                    fputc(buf[i + j] >= 0x20 && buf[i + j] < 0x7f ? buf[i + j] : '.', stderr);
                }
                fprintf(stderr, "|\n");
                hits++;
            }
        }
    }
    fprintf(stderr, "apfind: done, %u hits\n", hits);
}

static void best1700_ap_find_install(Best1700MachineState *s)
{
    const char *e = getenv("OURS_AP_FIND");
    char *dup, *tok, *save;

    if (!e) {
        return;
    }
    dup = g_strdup(e);
    for (tok = strtok_r(dup, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *at = strchr(tok, '@');
        char *c1 = strchr(tok, ':');
        char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        ApFind *k;

        if (!at || !c1 || !c2 || c2 > at || (size_t)(c1 - tok) >= sizeof(k->text)) {
            continue;
        }
        k = g_new0(ApFind, 1);
        k->s = s;
        memcpy(k->text, tok, c1 - tok);
        k->tl = c1 - tok;
        if (k->tl > 2 && k->text[0] == 'x' && k->text[1] == '=') {   /* "x=<hex bytes>": raw byte pattern, e.g. a little-endian pointer */
            size_t n = 0;
            for (size_t i = 2; i + 1 < k->tl && n < sizeof(k->text); i += 2, n++) {
                char h[3] = { k->text[i], k->text[i + 1], 0 };
                k->text[n] = (char)strtoul(h, NULL, 16);
            }
            k->tl = n;
        }
        k->start = strtoul(c1 + 1, NULL, 16);
        k->end = strtoul(c2 + 1, NULL, 16);
        k->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, best1700_ap_find_fire, k);
        timer_mod(k->timer, strtoul(at + 1, NULL, 10));
    }
    g_free(dup);
}

typedef struct PcSample {
    Best1700MachineState *s;
    int core;
    int64_t end_ms, period_ms;
    QEMUTimer *timer;
    bool cur_on;              /* OURS_PC_SAMPLE_CUR set */
    uint32_t cur_addr;        /* address of a 32-bit pointer word in guest memory */
    unsigned field_size;      /* 0: no field; else 1, 2 or 4 bytes read at pointer + field_off */
    uint32_t field_off;
} PcSample;

/* The OURS_PC_SAMPLE_CUR fields (cur_on .. field_off) as parsed at every start by best1700_pc_sample_cur_parse; the rest is 0. */
static PcSample best1700_pc_cur;

/* HARNESS diagnostic (env OURS_PC_SAMPLE="<core or -1 for all>:<start ms>:<end ms>:<period ms>"): every period of virtual time print one core's (or every core's) pc, lr, sp,
 * halted flag. Read-only, off by default; the pc is as of the last translation block boundary (approximate). */
static void best1700_pc_sample_fire(void *opaque)
{
    PcSample *k = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000;

    for (int i = 0; i < BEST1700_CORE_COUNT; i++) {
        ARMCPU *c = k->s->core[i].cpu.cpu;

        if (k->core >= 0 && k->core != i) {
            continue;
        }
        fprintf(stderr, "pcsamp: t=%lldms core=%d cpu_index=%d pc=%08x lr=%08x sp=%08x halted=%d", (long long)now, i, CPU(c)->cpu_index,
                c->env.regs[15], c->env.regs[14], c->env.regs[13], CPU(c)->halted);
        if (k->cur_on) {   /* OURS_PC_SAMPLE_CUR (see best1700_pc_sample_install): read-only */
            AddressSpace *as = &k->s->core[i].address_space;
            uint32_t cur = 0;
            bool ok = address_space_read(as, k->cur_addr, MEMTXATTRS_UNSPECIFIED, &cur, 4) == MEMTX_OK;

            cur = le32_to_cpu(cur);
            fprintf(stderr, " cur=%08x", cur);
            if (k->field_size) {
                uint8_t f[4] = { 0 };
                uint64_t fa = (uint64_t)cur + k->field_off;

                /* RAM or ROM only (best1700_hci_trace_read): a pointer into a device is never read, no read side effects */
                if (ok && cur && fa + k->field_size - 1 <= UINT32_MAX &&
                    best1700_hci_trace_read(as, fa, f, k->field_size)) {
                    fprintf(stderr, " field=0x%0*x", (int)k->field_size * 2,
                            k->field_size == 1 ? f[0] : k->field_size == 2 ? lduw_le_p(f) : ldl_le_p(f));
                } else {
                    fprintf(stderr, " field=none");
                }
            }
            fprintf(stderr, " exc=%u basepri=%u", c->env.v7m.exception, c->env.v7m.basepri[0]);
        }
        fprintf(stderr, "\n");
    }
    if (now + k->period_ms <= k->end_ms) {
        timer_mod(k->timer, now + k->period_ms);
    }
}

/*
 * OURS_PC_SAMPLE_CUR=<hex address>[:<hex field offset>[:<field size 1, 2 or 4>]] (all values the user's): each sample
 * also prints the 32-bit word at that address as cur= (for example a pointer the guest keeps to its running task),
 * with a field offset the field-size bytes at cur + offset as field= (little-endian, size 4 when not given; none when
 * the word is 0, when cur + offset is not RAM or ROM, or when a read fails), then the exception number and basepri.
 * Parsed at every start, so a malformed value is a start error also when the sampler is not installed.
 */
static void best1700_pc_sample_cur_parse(void)
{
    const char *ce = getenv("OURS_PC_SAMPLE_CUR");
    unsigned long long addr, off = 0, size = 0;
    char *end;
    bool bad;

    if (!ce || !*ce) {
        return;
    }
    bad = !g_ascii_isxdigit(*ce);
    errno = 0;
    addr = strtoull(ce, &end, 16);
    bad |= errno != 0 || addr > UINT32_MAX;
    if (!bad && *end == ':') {
        bad |= !g_ascii_isxdigit(end[1]);
        off = strtoull(end + 1, &end, 16);
        bad |= errno != 0 || off > UINT32_MAX;
        size = 4;
        if (!bad && *end == ':') {
            bad |= !g_ascii_isdigit(end[1]);
            size = strtoull(end + 1, &end, 10);
            bad |= size != 1 && size != 2 && size != 4;
        }
    }
    if (bad || *end) {
        error_report("OURS_PC_SAMPLE_CUR must be <hex address>[:<hex field offset>[:<field size 1, 2 or 4>]]"
                     " with 32-bit address and offset, got '%s'", ce);
        exit(1);
    }
    best1700_pc_cur.cur_on = true;
    best1700_pc_cur.cur_addr = addr;
    best1700_pc_cur.field_off = off;
    best1700_pc_cur.field_size = size;
}

static void best1700_pc_sample_install(Best1700MachineState *s)
{
    const char *e = getenv("OURS_PC_SAMPLE");
    int core;
    long long st, en, per;
    PcSample *k;

    if (!e || sscanf(e, "%d:%lld:%lld:%lld", &core, &st, &en, &per) != 4 || core >= BEST1700_CORE_COUNT || per <= 0) {
        return;
    }
    k = g_new(PcSample, 1);
    *k = best1700_pc_cur;   /* the OURS_PC_SAMPLE_CUR fields, see best1700_pc_sample_cur_parse */
    k->s = s;
    k->core = core;
    k->end_ms = en;
    k->period_ms = per;
    k->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, best1700_pc_sample_fire, k);
    timer_mod(k->timer, st);
}

static void best1700_init(MachineState *machine)
{
    bes_runtime_config_lock();
    Best1700MachineState *s = MIBAND_BEST1700(machine);
    static const hwaddr i2c_base[BEST1700_I2C_COUNT] = {
        0x40006000, 0x40007000, 0x40075000, 0x40076000, 0x40077000,
    };
    static const hwaddr bth_i2c_base[BEST1700_I2C_COUNT] = {
        0x50006000, 0x50007000, 0x50008000, 0x5000a000, 0x5000d000,
    };
    ours_air_check_env();   /* one place for OURS_AIR checks at machine init, whatever the controller configuration */
    best1700_pc_sample_cur_parse();   /* OURS_PC_SAMPLE_CUR is checked at every start, the sampler or not */
    if (s->btc_real_boot && !s->bth_real_boot) {
        error_setg(&error_fatal,
                   "btc-real-boot requires bth-real-boot for shared SRAM ownership");
    }
    /* Validate after all properties are set, independently of option order.
     * Every supported calibration interval must fit the 31-bit counter. */
    if (s->btc_cal_ref_hz < s->btc_lpo_hz ||
        (uint64_t)s->btc_cal_ref_hz * 256 / s->btc_lpo_hz > INT32_MAX) {
        error_setg(&error_fatal, "invalid BTC calibration clock ratio");
    }
    unsigned cpu_count = BEST1700_CORE_COUNT + s->btc_real_boot;

    if (machine->smp.cpus != cpu_count || machine->smp.max_cpus != cpu_count) {
        error_setg(&error_fatal, "this BEST1700 configuration requires -smp %u",
                   cpu_count);
    }
    if (best1700_doorbell_overlaps_aon(s->doorbell_base)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "best1700 doorbell base 0x%08" PRIx32
                      " overlaps AON; using 0x%08" PRIx32 "\n",
                      s->doorbell_base, BEST1700_DOORBELL_BASE);
        s->doorbell_base = BEST1700_DOORBELL_BASE;
    }
    memory_region_init_ram(&s->shared_storage, NULL, "best1700.ipc-shared",
                           BEST1700_SHARED_SIZE, &error_fatal);
    if (s->cp_real_boot) {
        best1700_cp_init(&s->cp_control);
        best1700_m55_ipc_init(&s->m55_ipc);
    }
    if (s->bth_real_boot) {
        best1700_bth_init(&s->bth, OBJECT(s));
        best1700_bth_peek_install(s);
        best1700_ap_dump_install(s);
        best1700_ap_save_install(s);
        best1700_ap_find_install(s);
        best1700_pc_sample_install(s);
        s->bth_cmu_reset = true;
        best1700_bth_power_init(&s->bth_power, OBJECT(s));
        s->bth_irq = qemu_allocate_irqs(best1700_bth_irq_input, s,
                                       G_N_ELEMENTS(s->bth_irq_level));
        best1700_sys_bth_ipc_init(&s->sys_bth_ipc, OBJECT(s));
        best1700_bth_memsc_init(&s->bth_memsc, OBJECT(s));
        best1700_bth_timing_init(&s->bth_timing, OBJECT(s),
                                 BEST1700_SLOW_TIMER_HZ, BEST1700_FAST_TIMER_HZ);
        best1700_bth_timing_set_wake_callback(&s->bth_timing,
                                             best1700_bth_wake_changed, s);
        for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_spi); i++) {
            g_autofree char *name = g_strdup_printf("best1700.bth-spi%u", i);

            best1700_spi_init(&s->bth_spi[i], OBJECT(s), name,
                               BEST1700_FAST_TIMER_HZ * 4);
        }
        best1700_bth_timing_set_spi_clock_callback(&s->bth_timing,
            BEST1700_FAST_TIMER_HZ * 4, best1700_bth_spi_clock, s);
        for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_cache); i++) {
            g_autofree char *name = g_strdup_printf("best1700.bth-cache%u", i);
            best1700_cache_init(&s->bth_cache[i], OBJECT(s), name);
        }
    }
    best1700_memsc_init(&s->sys_memsc, 8);
    best1700_memsc_init(&s->aon_memsc, 16);
    s->sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(s->sysclk, 100000000);
    s->refclk = clock_new(OBJECT(machine), "REFCLK");
    clock_set_hz(s->refclk, 1000000);
    best1700_ispi_init(&s->ispi);
    s->display_bridge = miband_display_bridge_new(BEST1700_DISPLAY_WIDTH,
                                                   BEST1700_DISPLAY_HEIGHT);
    s->panel = miband_panel_new(0, BEST1700_DISPLAY_WIDTH,
                                BEST1700_DISPLAY_HEIGHT);
    g_assert(s->panel);
    miband_panel_connect_display(s->panel, s,
                                 best1700_panel_present);
    miband_panel_connect_te(s->panel, s, best1700_panel_te);
    for (unsigned i = 0; i < G_N_ELEMENTS(s->channels); i++) {
        s->channels[i].shared_base = s->shared_base + i * 0x10000;
        s->channels[i].doorbell = s->doorbell_base + i * 4;
        s->channels[i].vring_size = 256;
        s->channels[i].registered = true;
        s->channels[i].ready = true;
    }
    if (s->bth_real_boot) {
        s->channels[1].registered = false;
        s->channels[1].ready = false;
    }
    best1700_init_core(s, 0, "ap", s->image_flash_base[0],
                       s->image_code_offset[0],
                       s->boot_sp, s->boot_pc, true);
    best1700_ispi_create_bus(&s->ispi,
                            qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 23));
    best1700_flash_set_backing(&s->flash_controller,
        memory_region_get_ram_ptr(&s->core[0].flash), BEST1700_FLASH_SIZE);
    best1700_flash_set_changed(&s->flash_controller, best1700_nor_changed,
                               &s->core[0]);
    sysbus_realize(SYS_BUS_DEVICE(&s->flash_controller), &error_fatal);
    memory_region_add_subregion_overlap(&s->core[0].space,
        BEST1700_FLASH_CTRL_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->flash_controller), 0), 2);
    ours_nand_create(&s->core[0].space, 0x40198000, 0x34000000);
    s->core[0].nand_rx_dma = true;
    ours_nand_set_rx_kick(best1700_ap_nand_rx_kick, &s->core[0]);
    /*
     * HARNESS ASSUMPTION: erased flash after the end of the AP flash window.  The size is the user's
     * value (firmware profile key nor.tail_size); the place is the end of the window the machine
     * already maps in the non-cached view.  Without the key nothing is mapped, and a read past the
     * window is rejected by the bus as before.
     */
    {
        uint64_t chip, tail;

        if (getenv("OURS_FF_PAD")) {
            error_report("OURS_FF_PAD is retired: put the size in the firmware profile as nor.tail_size (docs/fwprofile.md)");
            exit(1);
        }
        if (ours_fwprofile_u64("nor.chip_size", &chip) && chip > BEST1700_FLASH_SIZE) {
            error_report("the firmware profile says the NOR chip is 0x%" PRIx64 " bytes; the machine maps 0x%x bytes of it",
                         chip, BEST1700_FLASH_SIZE);
            exit(1);
        }
        if (ours_fwprofile_u64("nor.tail_size", &tail) && tail) {
            if (tail > 0x10000000ull) {
                error_report("firmware profile key nor.tail_size is 0x%" PRIx64 ", more than the 256 MiB limit", tail);
                exit(1);
            }
            ours_nor_tail_create(&s->core[0].space,
                                 (hwaddr)s->core[0].flash_base + 0x20000000u + BEST1700_FLASH_SIZE, tail);
        }
    }
    ours_regstub_create_from_env("OURS_REGSTUB_EXTRA", &s->core[0].space);
    sysbus_realize(SYS_BUS_DEVICE(&s->psram_controller), &error_fatal);
    memory_region_add_subregion_overlap(&s->core[0].space,
        BEST1700_PSRAM_CTRL_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->psram_controller), 0), 2);
    Best1700IspiEndpoint psram_analog = {
        .opaque = &s->psram_controller,
        .read = best1700_psram_ispi_read,
        .write = best1700_psram_ispi_write,
    };
    best1700_ispi_connect_endpoint(&s->ispi, 5, &psram_analog);
    for (unsigned i = 0; i < G_N_ELEMENTS(s->page_spy); i++) {
        SysBusDevice *spy = SYS_BUS_DEVICE(&s->page_spy[i]);
        sysbus_realize(spy, &error_fatal);
        memory_region_add_subregion_overlap(&s->core[0].space,
            best1700_page_spy_base[i], sysbus_mmio_get_region(spy, 0), 2);
    }
    SysBusDevice *tz_trigger = SYS_BUS_DEVICE(&s->tz_trigger);
    sysbus_realize(tz_trigger, &error_fatal);
    memory_region_add_subregion_overlap(&s->core[0].space, 0x400001e4,
        sysbus_mmio_get_region(tz_trigger, 0), 3);
    sysbus_connect_irq(tz_trigger, BEST1700_TZ_TRIGGER_IRQ_IND,
        qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 74));
    sysbus_connect_irq(tz_trigger, BEST1700_TZ_TRIGGER_IRQ_DONE,
        qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 75));
    memory_region_init_alias(&s->emmc_dma, OBJECT(s), "best1700.emmc-dma",
                             &s->core[0].space, 0, UINT64_MAX);
    object_property_set_link(OBJECT(&s->emmc), "dma", OBJECT(&s->emmc_dma),
                              &error_fatal);
    sysbus_realize(SYS_BUS_DEVICE(&s->emmc), &error_fatal);
    sysbus_realize(SYS_BUS_DEVICE(&s->sec), &error_fatal);
    memory_region_add_subregion_overlap(&s->core[0].space, 0x40088000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->sec), 0), 2);
    qdev_connect_gpio_out_named(DEVICE(&s->sec), "emmc-nonsecure", 0,
        qdev_get_gpio_in_named(DEVICE(&s->emmc), "dma-nonsecure", 0));
    memory_region_add_subregion_overlap(&s->core[0].space, 0x40150000,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->emmc), 0), 2);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->emmc), 0,
        qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 26));
    if (s->emmc_drive && *s->emmc_drive) {
        miband_emmc_attach(qdev_get_child_bus(DEVICE(&s->emmc.host), "sd-bus"),
                           s->emmc_drive, &error_fatal);
    }
    sysbus_realize(SYS_BUS_DEVICE(&s->gpio), &error_fatal);
    ours_scn_register_gpio(&s->gpio, 0);       /* scenario triggers name this controller block 0 */
    for (unsigned i = 0; i < G_N_ELEMENTS(best1700_gpio_mmio_base); i++) {
        memory_region_add_subregion_overlap(&s->core[0].space,
            best1700_gpio_mmio_base[i],
            sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->gpio), i), 2);
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->gpio), 0,
        qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 2));
    best1700_gpio_hold_from_env(&s->gpio);   /* OURS_GPIO_HOLD, default off */
    Best1700DsiPanelEndpoint panel = {
        .opaque = s,
        .read = best1700_panel_read,
        .write = best1700_panel_write,
    };
    sysbus_realize(SYS_BUS_DEVICE(&s->dsi), &error_fatal);
    best1700_dsi_connect_panel(&s->dsi, &panel);
    memory_region_add_subregion_overlap(&s->core[0].space, BEST1700_DSI_BASE,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->dsi), 0), 2);
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->dsi), 0,
        qdev_get_gpio_in(DEVICE(&s->core[0].cpu), BEST1700_DSI_IRQ));
    for (unsigned i = 0; i < BEST1700_I2C_COUNT; i++) {
        SysBusDevice *controller = SYS_BUS_DEVICE(&s->i2c[i]);
        DEVICE(controller)->id = g_strdup_printf("best1700-i2c%u", i);
        sysbus_realize(controller, &error_fatal);
        memory_region_add_subregion_overlap(&s->core[0].space, i2c_base[i],
                                             sysbus_mmio_get_region(controller, 0),
                                             2);
        sysbus_connect_irq(controller, 0,
                           qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 50 + i));
    }
    if (getenv("OURS_KNOB")) {
        /* HARNESS ASSUMPTION A1: optical knob sensor on I2C port 0, address 0x74 (7-bit), IRQ on GPIO pin 78 (0x4e).
         * Off unless OURS_KNOB is set. */
        I2CSlave *knob = i2c_slave_new("ots-knob", 0x74);
        object_property_set_link(OBJECT(knob), "target", OBJECT(&s->gpio), &error_fatal);
        i2c_slave_realize_and_unref(knob, s->i2c[0].bus, &error_fatal);
    }
    if (getenv("OURS_BATT")) {
        /* HARNESS ASSUMPTION: MAX17335-family gauge, main 0x36 + extended 0x0b on I2C port 0, fixed scenario from OURS_BATT_*
         * Off unless OURS_BATT is set. */
        i2c_slave_create_simple(s->i2c[0].bus, "max17335", 0x36);
        i2c_slave_create_simple(s->i2c[0].bus, "max17335", 0x0b);
    }
    miband_lcdc_init(&s->lcdc, miband_panel_endpoint(s->panel),
                     32, BEST1700_DISPLAY_WIDTH, BEST1700_DISPLAY_HEIGHT,
                     memory_region_get_ram_ptr(&s->core[0].psram),
                     BEST1700_PSRAM_SIZE,
                     memory_region_get_ram_ptr(&s->core[0].ram),
                     BEST1700_RAM_SIZE);
    miband_lcdc_set_base(&s->lcdc, BEST1700_LCDC_BASE);
    miband_lcdc_set_memory(&s->lcdc, s, best1700_display_memory);
    if (!s->lcdc_transfer_us && g_getenv("MIBAND_LCDC_TRANSFER_US")) {
        /* Experiment override for launchers that own the -M line. */
        s->lcdc_transfer_us = MIN(strtoul(g_getenv("MIBAND_LCDC_TRANSFER_US"),
                                          NULL, 10), 100000);
    }
    miband_lcdc_set_transfer_ns(&s->lcdc, (uint64_t)s->lcdc_transfer_us * 1000);
    miband_lcdc_connect_irq(&s->lcdc,
                            qdev_get_gpio_in(DEVICE(&s->core[0].cpu),
                                             BEST1700_LCDC_IRQ));
    memory_region_init_io(&s->lcdc_region, NULL, &best1700_lcdc_ops, s,
                          "best1700.lcdc", BEST1700_LCDC_SIZE);
    memory_region_add_subregion(&s->core[0].space, BEST1700_LCDC_BASE,
                                &s->lcdc_region);
    /* ours: our own LCDC overlays the third-party-model region when OURS_LCDC is set. */
    ours_lcdc_create(&s->core[0].space, &s->core[0].address_space, BEST1700_LCDC_BASE,
                     qdev_get_gpio_in(DEVICE(&s->core[0].cpu), BEST1700_LCDC_IRQ),
                     &s->gpio);
    /* The shared GC NanoUltraV engine executes guest command buffers and
     * writes guest RAM. BEST1700 owns its identity, bus mapping and IRQ. */
    /* HARNESS ASSUMPTION H14: a command the renderer subset cannot draw still raises the completion IRQ (the real GPU always completes), and
     * is counted and logged loudly ("gpu-unrendered:" lines and a per-reason table in the QEMU log). Before this the model withheld the IRQ, which made
     * the guest poll the status register for ~1 s per submission (a menu stall). Env OURS_GPU_WITHHOLD_UNRENDERED=1 restores
     * the old withholding. Unrendered draws leave their pixels missing in the frames. */
    miband_gpu_init(&s->gpu, NULL, 0, NULL, 0, getenv("OURS_GPU_WITHHOLD_UNRENDERED") == NULL, true);
    miband_gpu_set_bus(&s->gpu, BEST1700_GPU_BASE, 0x265, 0x2002, 0x420, 0,
                       s, best1700_gpu_memory);
    miband_gpu_det_setup(best1700_gpu_memory, s);   /* ours: GPU detector switches (H92, H93); default off, nothing installed */
    miband_gpu_connect_irq(&s->gpu,
                          qdev_get_gpio_in(DEVICE(&s->core[0].cpu),
                                           BEST1700_GPU_IRQ));
    memory_region_init_io(&s->gpu_region, OBJECT(s), &best1700_gpu_ops, s,
                          "best1700.gpu", BEST1700_GPU_SIZE);
    memory_region_add_subregion_overlap(&s->core[0].space, BEST1700_GPU_BASE,
                                        &s->gpu_region, 1);
    best1700_init_core(s, 1, "cp", s->image_flash_base[1],
                       s->image_code_offset[1],
                       BEST1700_RAM_BASE + BEST1700_RAM_SIZE - 16,
                       BEST1700_STUB_PC, false);
    if (s->cp_real_boot) {
        best1700_connect_cp_memory(s);
    }
    best1700_init_core(s, 2, "bth", s->image_flash_base[2],
                       s->image_code_offset[2],
                       BEST1700_RAM_BASE + BEST1700_RAM_SIZE - 16,
                       BEST1700_STUB_PC, false);
    best1700_open_bth_nor(s);
    if (s->bth_real_boot) {
        /*
         * BTH owns two DMA instances. Their register blocks share the
         * eight-channel register layout. The driver's allocation limits
         * and the six/four timestamp capture inputs are not register-window
         * limits: original initialization clears all eight CONFIG words.
         */
        best1700_dma_init(&s->bth_dma[0], OBJECT(s), "best1700.bth-audma",
                          6, &s->core[2].address_space);
        best1700_dma_init(&s->bth_dma[1], OBJECT(s), "best1700.bth-gpdma",
                          6 /* H104 */, &s->core[2].address_space);
        best1700_dma_connect_terminal(&s->bth_dma[0], s,
                                      best1700_bth_audma_terminal);
        best1700_dma_connect_terminal(&s->bth_dma[1], s,
                                      best1700_bth_gpdma_terminal);
        best1700_dma_connect_periph_ready(&s->bth_dma[1], s,
                                          ours_bth_gpdma_periph_ready);
        memory_region_add_subregion_overlap(&s->core[2].space, 0x50170000,
                                            &s->bth_dma[0].iomem, 5);
        memory_region_add_subregion_overlap(&s->core[2].space, 0x50130000,
                                            &s->bth_dma[1].iomem, 5);
        best1700_dma_set_irq(&s->bth_dma[0],
                             s->bth_irq[30]);
        best1700_dma_set_irq(&s->bth_dma[1],
                             s->bth_irq[29]);
        /* one audio chip, seen by all three cores at the same address (H100). Off by default: OURS_CODEC=1 maps it; unset
         * or any other value leaves 0x50300000 to the bth-periph window as in earlier versions of this tree, so the snapshot
         * code never refuses for it. It stays off by default until a guest is seen to take samples through it. */
        {
            const char *on = getenv("OURS_CODEC"), *file = getenv("OURS_MIC_FILE");

            if (on && !strcmp(on, "1")) {
                fprintf(stderr, "ours-codec: on (OURS_CODEC=1): the microphone's chip at 0x%08x (H100 to H104)\n",
                        (unsigned)OURS_CODEC_BASE);
                ours_codec_create(OBJECT(s), &s->bth_dma[1]);
                for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
                    g_autofree char *name = g_strdup_printf("best1700.%s.ours-codec", s->core[i].name);

                    memory_region_init_alias(&ours_codec.view[i], OBJECT(s), name, &ours_codec.io, 0, OURS_CODEC_SIZE);
                    memory_region_add_subregion(&s->core[i].space, OURS_CODEC_BASE, &ours_codec.view[i]);
                }
            } else if (file && *file) {
                fprintf(stderr, "OURS_MIC_FILE is set but the microphone's chip is off: set OURS_CODEC=1 as well\n");
                exit(1);
            }
        }
    }
    best1700_rf_matrix_init(&s->rf_matrix, OBJECT(s));
    for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
        g_autofree char *name = g_strdup_printf("best1700.%s.rf-matrix",
                                               s->core[i].name);
        memory_region_init_alias(&s->rf_matrix_view[i], OBJECT(s), name,
            &s->rf_matrix.iomem, 0, BEST1700_RF_MATRIX_SIZE);
        memory_region_add_subregion(&s->core[i].space,
            BEST1700_RF_MATRIX_BASE, &s->rf_matrix_view[i]);
    }
    best1700_flash_set_backing(&s->bth_flash_controller,
        memory_region_get_ram_ptr(&s->core[2].flash), BEST1700_FLASH_SIZE);
    best1700_flash_set_changed(&s->bth_flash_controller,
                               best1700_nor_changed, &s->core[2]);
    sysbus_realize(SYS_BUS_DEVICE(&s->bth_flash_controller), &error_fatal);
    for (unsigned i = 0; i < BEST1700_I2C_COUNT; i++) {
        SysBusDevice *controller = SYS_BUS_DEVICE(&s->bth_i2c[i]);

        DEVICE(controller)->id = g_strdup_printf("best1700-bth-i2c%u", i);
        sysbus_realize(controller, &error_fatal);
        if (s->bth_real_boot) {
            for (unsigned index = 0; index < BEST1700_CORE_COUNT; index++) {
                Best1700Core *core = &s->core[index];
                g_autofree char *name = g_strdup_printf(
                    "best1700.%s.bth-i2c%u", core->name, i);

                memory_region_init_alias(&core->bth_i2c[i], OBJECT(s), name,
                    sysbus_mmio_get_region(controller, 0), 0,
                    BEST1700_I2C_MMIO_SIZE);
                memory_region_add_subregion_overlap(&core->space,
                    bth_i2c_base[i], &core->bth_i2c[i], 4);
            }
            sysbus_connect_irq(controller, 0,
                s->bth_irq[39 + i]);
        }
    }
    if (getenv("OURS_IMU")) {
        /* HARNESS ASSUMPTION: IMU on the BTH side I2C port 1 (controller 0x50007000): ST part at 7-bit 0x6A (id register 0x6B),
         * or ICM-45608 at 0x68 (OURS_IMU=icm45608), or dsv16x. Register-level, no samples yet.
         * Off unless OURS_IMU is set. */
        const char *part = getenv("OURS_IMU");
        I2CSlave *imu;

        if (!strcmp(part, "1")) {
            part = "st6b";                       /* id register 0x6B; OURS_IMU=st6c selects the datasheet value 0x6C (H16 probe case) */
        }
        imu = i2c_slave_new("ots-imu", strcmp(part, "icm45608") ? 0x6a : 0x68);
        qdev_prop_set_string(DEVICE(imu), "part", part);
        if (getenv("OURS_IMU_SAMPLES") && s->bth_real_boot) {
            /* HARNESS ASSUMPTION (IMU sample path, ST parts): a private GPIO block for the BTH core (same register map as the AP's,
             * all 15 regions, interrupt gate included) mapped over the BTH core's own view and raised on BTH NVIC line 2;
             * the IMU INT1 output drives pin 17; the controller on I2C port 1 gets a 512-byte
             * RX FIFO so a 7n-byte FIFO burst fits. Off unless OURS_IMU_SAMPLES is set. */
            sysbus_realize(SYS_BUS_DEVICE(&s->bth_gpio), &error_fatal);
            ours_scn_register_gpio(&s->bth_gpio, 1);   /* scenario triggers: block 1 */
            s->bth_gpio.trace = getenv("OURS_BTHGPIO_TRACE") != NULL;
            s->bth_gpio.gate_open = getenv("OURS_BTHGPIO_GATE") != NULL;
            uint64_t bth_status_base[3];
            uint64_t bth_gate0 = ours_fwprofile_require_u64("OURS_IMU_SAMPLES on the BTH core", "bth.gpio_gate0");
            if (ours_fwprofile_u64_list("bth.gpio_status_base", bth_status_base, 3) != 3) {
                error_report("OURS_IMU_SAMPLES on the BTH core needs the firmware profile key 'bth.gpio_status_base' with three values (docs/fwprofile.md)");
                exit(1);
            }
            for (unsigned g = 0; g < G_N_ELEMENTS(best1700_gpio_mmio_base); g++) {
                /* HARNESS ASSUMPTION H10: the BTH instance serves the AP model's pending-status function (regions 6..8) at three
                 * per-bank status addresses that differ from the AP's (profile key bth.gpio_status_base, three values).
                 * INFERRED equivalence. */
                hwaddr base = (g >= 6 && g <= 8) ? (hwaddr)bth_status_base[g - 6] : best1700_gpio_mmio_base[g];
                /* HARNESS ASSUMPTION H11: bank 0's interrupt gate (region 3) sits at a profile address (key bth.gpio_gate0), with
                 * the same gate bit as the AP gate write.
                 * Banks 1 and 2 keep the AP addresses (pin 17 is in bank 0). */
                if (g == 3) { base = (hwaddr)bth_gate0; }
                memory_region_add_subregion_overlap(&s->core[2].space, base,
                    sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->bth_gpio), g), 8);
            }
            sysbus_connect_irq(SYS_BUS_DEVICE(&s->bth_gpio), 0, s->bth_irq[2]);
            s->bth_i2c[1].rx_depth = BEST1700_I2C_MAX_FIFO;
            qdev_prop_set_bit(DEVICE(imu), "samples", true);
            object_property_set_link(OBJECT(imu), "target", OBJECT(&s->bth_gpio), &error_fatal);
        }
        i2c_slave_realize_and_unref(imu, s->bth_i2c[1].bus, &error_fatal);
    }
    if (getenv("OURS_MAG")) {
        /* HARNESS ASSUMPTION H16: MEMSIC MMC5603NJ identity (7-bit 0x30, reg 0x39 = 0x10) on the BTH side I2C port 1 next to the IMU,
         * so an identity probe of that part succeeds. No measurement behaviour. Off unless OURS_MAG is set. */
        I2CSlave *mag = i2c_slave_new("ots-regdev", 0x30);
        qdev_prop_set_string(DEVICE(mag), "part", "mmc5603nj");
        i2c_slave_realize_and_unref(mag, s->bth_i2c[1].bus, &error_fatal);
    }
    if (getenv("OURS_LED")) {
        /* HARNESS ASSUMPTION H17: AW21104 LED driver identity at 7-bit 0x30 on AP I2C port 0, register 0x00 = 0x40, a plain register file
         * (register writes are stored and read back; nothing is drawn or lit). Lets an identity probe of that part succeed.
         * Off unless OURS_LED is set. */
        I2CSlave *led = i2c_slave_new("ots-regdev", 0x30);
        qdev_prop_set_string(DEVICE(led), "part", "aw21104");
        i2c_slave_realize_and_unref(led, s->i2c[0].bus, &error_fatal);
    }
    if (getenv("OURS_LIGHT")) {
        /* HARNESS ASSUMPTION H16: AP light sensor at 7-bit 0x48 on AP I2C port 0, register 0x3e = 0xe6 (its identity register).
         * Identity and register file only, no sample model. Off unless OURS_LIGHT is set. */
        I2CSlave *light = i2c_slave_new("ots-regdev", 0x48);
        qdev_prop_set_string(DEVICE(light), "part", "w1161");
        i2c_slave_realize_and_unref(light, s->i2c[0].bus, &error_fatal);
    }
    if (getenv("OURS_PMIC77713")) {
        /* HARNESS ASSUMPTION H74: display boost helper at 7-bit 0x70 on AP I2C port 1, a plain 256-byte register file: all registers reset 0, writes stored,
         * no identity register, no behaviour, ACK independent of GPIO 0x2b. Lets register reads and writes at 0x0c and 0x10 succeed.
         * Off unless OURS_PMIC77713=1; any other value is an error (only bus 1 is modelled).
         * Not part of the S4 snapshot: a snapshot save or load with this switch set is refused (s4_snapshot.c). */
        const char *pm = getenv("OURS_PMIC77713");
        if (strcmp(pm, "1") != 0) {
            error_report("OURS_PMIC77713 must be exactly 1 (bus 1 is the only modelled placement), got '%s'", pm);
            exit(1);
        }
        i2c_slave_create_simple(s->i2c[1].bus, "ours-pmic77713", 0x70);
    }
    ours_cr_arm(s);   /* H86, H87: off unless OURS_CHIP_RESET=1 */
    {   /* H89 (EMU-ONLY): remap windows of the AP NOR controller, off unless OURS_FLASH_REMAP=1 (see ours_remap_watch) */
        const char *fr = getenv("OURS_FLASH_REMAP");
        if (fr && *fr) {
            if (strcmp(fr, "1") != 0) {
                error_report("OURS_FLASH_REMAP must be exactly 1 (or unset/empty for off), got '%s'", fr);
                exit(1);
            }
            ours_remap_fs = &s->flash_controller;
            ours_remap_core = &s->core[0];
            best1700_flash_reg_watch = ours_remap_watch;
            fprintf(stderr, "ours-remap: armed: AP NOR controller +0x70/+0x80/+0x90/+0xb0 remap windows (HARNESS ASSUMPTION H89, effect GUESS)\n");
        }
    }
    ours_boot_remap_arm();   /* H91: off unless OURS_BOOT_REMAP=1 */
    {   /* H88 (EMU-ONLY): a third AP DMA instance, off unless OURS_DMA2=1; base and IRQ from the profile */
        const char *d2 = getenv("OURS_DMA2");
        if (d2 && *d2) {
            uint64_t base, irq;

            if (strcmp(d2, "1") != 0) {
                error_report("OURS_DMA2 must be exactly 1 (or unset/empty for off), got '%s'", d2);
                exit(1);
            }
            base = ours_fwprofile_require_u64("OURS_DMA2", "dma2.base");
            irq = ours_fwprofile_require_u64("OURS_DMA2", "dma2.irq");
            if (base < BEST1700_SYS_PERIPH_BASE ||
                base > BEST1700_SYS_PERIPH_BASE + BEST1700_SYS_PERIPH_SIZE - BEST1700_DMA_SIZE ||
                (base & (BEST1700_DMA_SIZE - 1)) ||
                base - BEST1700_SYS_PERIPH_BASE == BEST1700_DMA0_OFFSET ||
                base - BEST1700_SYS_PERIPH_BASE == BEST1700_DMA1_OFFSET) {
                error_report("OURS_DMA2: profile key 'dma2.base' (0x%" PRIx64 ") must be a 0x%x-aligned address inside"
                             " 0x%08x..0x%08x that is not the base of DMA0 or DMA1", base, BEST1700_DMA_SIZE,
                             BEST1700_SYS_PERIPH_BASE, BEST1700_SYS_PERIPH_BASE + BEST1700_SYS_PERIPH_SIZE - 1);
                exit(1);
            }
            if (irq >= 128 || irq == BEST1700_DMA0_IRQ || irq == BEST1700_DMA1_IRQ) {
                error_report("OURS_DMA2: profile key 'dma2.irq' (%" PRIu64 ") must be an AP interrupt line below 128"
                             " that DMA0 and DMA1 do not use", irq);
                exit(1);
            }
            ours_dma2_offset = base - BEST1700_SYS_PERIPH_BASE;
            ours_dma2_on = true;
            ours_dma2_core = &s->core[0];
            ours_dma2_irq = qdev_get_gpio_in(DEVICE(&s->core[0].cpu), irq);
            qemu_irq_lower(ours_dma2_irq);
            fprintf(stderr, "ours-dma2: armed: AP DMA instance 2 at 0x%08" PRIx64 ", IRQ %" PRIu64
                    ", NAND port wired (HARNESS ASSUMPTION H88)\n", base, irq);
        }
    }
    if (s->bth_real_boot) {
        for (unsigned index = 0; index < BEST1700_CORE_COUNT; index++) {
            Best1700Core *core = &s->core[index];
            g_autofree char *flash_name = g_strdup_printf(
                "best1700.%s.bth-flash-controller", core->name);

            memory_region_init_alias(&core->bth_flash_controller_view, OBJECT(s),
                flash_name,
                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->bth_flash_controller), 0),
                0, BEST1700_FLASH_MMIO_SIZE);
            memory_region_add_subregion_overlap(&core->space, 0x50140000,
                &core->bth_flash_controller_view, 4);

            for (unsigned side = 0; side < 2; side++) {
                g_autofree char *name = g_strdup_printf(
                    "best1700.%s.ipc-bank%u", core->name, side);

                memory_region_init_alias(&core->sys_bth_ipc_bank[side],
                    OBJECT(s), name, &s->sys_bth_ipc.bank[side], 0, 0x1000);
                memory_region_add_subregion_overlap(&core->space,
                    side == BEST1700_SYS_BTH_SYS ? 0x40000000 : 0x50000000,
                    &core->sys_bth_ipc_bank[side], 4);
            }
        }
        for (unsigned lane = 0; lane < 2; lane++) {
            best1700_sys_bth_ipc_connect_irq(&s->sys_bth_ipc,
                BEST1700_SYS_BTH_SYS, lane,
                qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 96 + lane),
                qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 94 + lane));
            best1700_sys_bth_ipc_connect_irq(&s->sys_bth_ipc,
                BEST1700_SYS_BTH_BTH, lane,
                s->bth_irq[73 + lane],
                s->bth_irq[65 + lane]);
            if (s->cp_real_boot) {
                best1700_sys_bth_ipc_connect_irq(&s->sys_bth_ipc,
                    BEST1700_SYS_BTH_SYS, lane + 2,
                    qdev_get_gpio_in(DEVICE(&s->core[1].cpu), 96 + lane),
                    qdev_get_gpio_in(DEVICE(&s->core[1].cpu), 94 + lane));
                best1700_sys_bth_ipc_connect_irq(&s->sys_bth_ipc,
                    BEST1700_SYS_BTH_BTH, lane + 2,
                    s->bth_irq[75 + lane],
                    s->bth_irq[67 + lane]);
            }
        }
        best1700_bth_connect_reset(&s->bth, s, best1700_bth_set_reset);
        best1700_bth_power_connect(&s->bth_power, s, best1700_bth_power_changed);
        best1700_bth_power_connect_lpu(&s->bth_power, s, best1700_bth_lpu_completed);
        s->core[2].peer_reset_done = best1700_bth_cpu_reset_done;
        s->core[2].peer_reset_opaque = s;
        for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
            memory_region_init_alias(&s->bth_power_view[i], OBJECT(s),
                "best1700.bth-power", &s->bth_power.iomem, 0,
                BEST1700_AON_WINDOW_SIZE);
            memory_region_add_subregion_overlap(&s->core[i].space,
                BEST1700_AON_PSC_BASE, &s->bth_power_view[i], 6);
        }
    }
    if (s->cp_real_boot) {
        Best1700AonEndpoint endpoint = best1700_cp_endpoint(&s->cp_control);

        for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
            s->core[i].m55_ipc = &s->m55_ipc;
            best1700_aon_connect_endpoint(&s->core[i].aon_cmu, &endpoint);
        }
        for (unsigned side = 0; side < BEST1700_M55_IPC_SIDES; side++) {
            for (unsigned channel = 0; channel < BEST1700_M55_IPC_CHANNELS;
                 channel++) {
                best1700_m55_ipc_connect_irq(&s->m55_ipc, side, channel,
                    qdev_get_gpio_in(DEVICE(&s->core[side].cpu), 88 + channel),
                    qdev_get_gpio_in(DEVICE(&s->core[side].cpu), 91 + channel));
            }
        }
        best1700_cp_connect_reset(&s->cp_control, &s->core[1],
                                   best1700_cp_set_control);
        s->channels[0].registered = false;
        s->channels[0].ready = false;
    }
    /* AP inspects the sensor boot header over the BTH flash bus. These are
     * views of the peer's storage, not copies in the AP NOR package. Keep
     * the legacy AP 0x08000000 compatibility view separate for now. */
    static const hwaddr bth_flash_base[] = {
        BEST1700_BTH_FLASH_NC_BASE, BEST1700_BTH_FLASH_BASE,
        BEST1700_BTH_FLASHX_BASE,
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(bth_flash_base); i++) {
        char name[48];

        g_snprintf(name, sizeof(name), "best1700.ap.bth-flash[%u]", i);
        memory_region_init_alias(&s->bth_flash_view[i], OBJECT(s), name,
                                  &s->core[2].flash, 0, BEST1700_FLASH_SIZE);
        memory_region_add_subregion(&s->core[0].space, bth_flash_base[i],
                                    &s->bth_flash_view[i]);
    }
    s->hifi4 = best1700_hifi4_new(&s->core[0].address_space,
        s->audio_endpoint_profile, s->audio_image,
        qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 76),
        qdev_get_gpio_in(DEVICE(&s->core[0].cpu), 79), &error_fatal);
    s->core[0].hifi4 = s->hifi4;
    best1700_dsp_reset(s);
    if (s->hifi4) {
        Best1700AonEndpoint endpoint = {
            .opaque = s,
            .read = best1700_dsp_aon_read,
            .write = best1700_dsp_aon_write,
        };
        for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
            best1700_aon_connect_endpoint(&s->core[i].aon_cmu, &endpoint);
        }
    }
    if (s->btc_real_boot) {
        best1700_init_btc(s);
    }
    if (s->bt_backend) {
        if (!s->btc_real_boot || !s->cp_real_boot || !s->bth_real_boot) {
            error_report("external HCI requires the complete CP/BTH/BTC topology");
            exit(1);
        }
        s->hci_router = best1700_hci_router_new(OBJECT(s),
            &s->core[1].address_space, &s->core[1].space, &s->core[0].space,
            &s->btc_ipc, s->bt_mailbox, s->bt_backend, &error_fatal);
        g_clear_pointer(&s->bt_backend, g_free);
        s->bt_exit.notify = best1700_bt_exit;
        qemu_add_exit_notifier(&s->bt_exit);
    }
    /* Host physical-memory clients use the AP bus view.  Peer CPUs retain
     * their independent address spaces and only share explicit windows. */
    memory_region_init_alias(&s->system_view, OBJECT(s), "best1700.ap-system",
                             &s->core[0].space, 0, UINT64_MAX);
    memory_region_add_subregion(get_system_memory(), 0, &s->system_view);
    if (s->netdev) {
        miband_net_machine_init(machine, &s->core[0].space, s->netdev,
                                &error_fatal);
    }
    s->workers_started = true;
    qemu_register_reset(best1700_reset, s);
    s->machine_done.notify = best1700_machine_done;
    qemu_add_machine_init_done_notifier(&s->machine_done);
}

static void best1700_instance_init(Object *obj)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);
    object_initialize_child(obj, "dsi", &s->dsi, TYPE_BEST1700_DSI);
    object_initialize_child(obj, "gpio", &s->gpio, TYPE_BEST1700_GPIO);
    /* Only when the IMU sample path asks for it (OURS_IMU and OURS_IMU_SAMPLES, bth real boot): an initialized but never realized child aborts
     * the machine at startup ("dev->realized"), which broke every run without those variables from 10:03 to 12:36 on 2026-11-12. */
    if (getenv("OURS_IMU") && getenv("OURS_IMU_SAMPLES")) {
        object_initialize_child(obj, "bth-gpio", &s->bth_gpio, TYPE_BEST1700_GPIO);
    }
    object_initialize_child(obj, "emmc", &s->emmc, TYPE_BEST1700_SDHCI);
    object_initialize_child(obj, "sec", &s->sec, TYPE_BEST1700_SEC);
    object_initialize_child(obj, "flash-controller", &s->flash_controller,
                              TYPE_BEST1700_FLASH);
    object_initialize_child(obj, "bth-flash-controller", &s->bth_flash_controller,
                              TYPE_BEST1700_FLASH);
    object_initialize_child(obj, "psram-controller", &s->psram_controller,
                             TYPE_BEST1700_PSRAM);
    object_initialize_child(obj, "tz-trigger", &s->tz_trigger,
                             TYPE_BEST1700_TZ_TRIGGER);
    for (unsigned i = 0; i < G_N_ELEMENTS(s->page_spy); i++) {
        char name[24];
        g_snprintf(name, sizeof(name), "page-spy[%u]", i);
        object_initialize_child(obj, name, &s->page_spy[i], TYPE_BEST1700_PAGE_SPY);
    }
    static const char * const nor_properties[] = {
        "die-count", "jedec-id", "uid0", "uid1",
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(nor_properties); i++) {
        g_autofree char *name = g_strdup_printf("nor-%s", nor_properties[i]);
        object_property_add_alias(obj, name, OBJECT(&s->flash_controller),
                                   nor_properties[i]);
        g_autofree char *bth_name = g_strdup_printf("bth-nor-%s", nor_properties[i]);
        object_property_add_alias(obj, bth_name, OBJECT(&s->bth_flash_controller),
                                   nor_properties[i]);
    }
    s->panel_te_pin = UINT32_MAX;
    /* Configurable simulation defaults, not measured board oscillators. */
    s->btc_cal_ref_hz = 48000000;
    s->btc_lpo_hz = 32000;
    s->btc_correction_ns = BEST1700_BTC_DEFAULT_CORRECTION_NS;
    s->btc_cpudump_sample_ns = BEST1700_BTC_CPUDUMP_DEFAULT_SAMPLE_NS;
    /* Child devices must be composed while the machine object is being
     * initialized.  Initializing ARMv7M children from machine->init leaves
     * them as plain Objects during the first DEVICE() cast on this QEMU
     * branch. */
    for (unsigned i = 0; i < BEST1700_CORE_COUNT; i++) {
        char name[16];
        g_snprintf(name, sizeof(name), "core[%u]", i);
        object_initialize_child(obj, name, &s->core[i].cpu, TYPE_ARMV7M);
    }
    for (unsigned i = 0; i < BEST1700_I2C_COUNT; i++) {
        char name[16];
        g_snprintf(name, sizeof(name), "i2c[%u]", i);
        object_initialize_child(obj, name, &s->i2c[i], TYPE_BEST1700_I2C);
        g_snprintf(name, sizeof(name), "bth-i2c[%u]", i);
        object_initialize_child(obj, name, &s->bth_i2c[i], TYPE_BEST1700_I2C);
    }
    s->boot_sp = BEST1700_RAM_BASE + BEST1700_RAM_SIZE - 16;
    s->boot_pc = BEST1700_AP_BASE + 0x1c0000u + 1;
    s->boot_rom_size = 0x20000u;
    s->image_flash_base[0] = BEST1700_AP_BASE;
    s->image_flash_base[1] = 0x10980000u;
    s->image_flash_base[2] = 0x2c000000u;
    s->image_flash_base[3] = 0x100c0000u;
    s->image_code_offset[0] = 0x1c0000u;
    s->image_code_offset[1] = 0x980000u;
    s->image_code_offset[2] = 0;
    s->image_code_offset[3] = 0xc0000u;
    s->image_entry[0] = s->boot_pc;
    s->image_entry[1] = 0x10980001u;
    s->image_entry[2] = 0x2c000001u;
    s->image_entry[3] = 0x100c0001u;
    s->shared_base = BEST1700_SHARED_BASE;
    s->doorbell_base = BEST1700_DOORBELL_BASE;
    s->profile_id = g_strdup("synthetic");
}

static void best1700_idau_check(IDAUInterface *ii, uint32_t address,
                               int *iregion, bool *exempt, bool *ns, bool *nsc)
{
    Best1700MachineState *s = MIBAND_BEST1700(ii);
    uint64_t flash_base = s->core[0].flash_base;
    uint64_t normalized = address;
    bool flash_alias = false;

    if (address >= 0x08000000 && address < 0x08000000 + BEST1700_FLASH_SIZE) {
        normalized = flash_base + (address - 0x08000000);
        flash_alias = true;
    } else if (address >= flash_base + 0x20000000 &&
               address < flash_base + 0x20000000 + BEST1700_FLASH_SIZE) {
        normalized = address - 0x20000000;
        flash_alias = true;
    }
    /* The explicit secure TCM/peripheral aliases retain secure attribution
     * even where software declares the encompassing address range nonsecure.
     * Other addresses remain governed by the CPU's guest-programmed SAU. */
    bool secure_alias = (address >= 0x04100000 && address < 0x04200000) ||
                        (address >= 0x24000000 && address < 0x24400000) ||
                        (address >= 0x44000000 && address < 0x44400000);
    /* A broad SAU region over an alternate flash view must not expose the
     * secure image slot. Keep the NS AP slot accessible through those views.
     * Only the primary view supplies NSC gateways under guest SAU control.
     * The loader has validated that this slot ends before the AP image. */
    if (s->secure_boot && flash_alias &&
        normalized >= (uint64_t)s->image_flash_base[3] + s->image_code_offset[3] &&
        normalized < flash_base + s->core[0].code_offset) {
        secure_alias = true;
    }
    *iregion = address >> 26;
    *exempt = (address & 0xeff00000) == 0xe0000000;
    *ns = !secure_alias;
    *nsc = !secure_alias;
}

static void best1700_machine_class_init(ObjectClass *oc, void *data)
{
    bes_runtime_config_property(oc);
    MachineClass *mc = MACHINE_CLASS(oc);
    IDAUInterfaceClass *iic = IDAU_INTERFACE_CLASS(oc);
    iic->check = best1700_idau_check;
    mc->desc = "Configurable BEST1700 multi-core execution scaffold";
    mc->init = best1700_init;
    mc->reset = best1700_machine_reset;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m55");
    mc->default_ram_size = BEST1700_RAM_SIZE;
    mc->min_cpus = BEST1700_CORE_COUNT;
    mc->default_cpus = BEST1700_CORE_COUNT;
    mc->max_cpus = BEST1700_CORE_COUNT + 1;
    object_class_property_add_str(oc, "bt-backend", best1700_get_bt_backend,
                                  best1700_set_bt_backend);
    object_class_property_add_str(oc, "bt-mailbox", best1700_get_bt_mailbox,
                                  best1700_set_bt_mailbox);
    object_class_property_add_str(oc, "bt-status", best1700_get_bt_status, NULL);
    object_class_property_add(oc, "boot-sp", "uint32",
                              best1700_get_boot_vector, best1700_set_boot_vector,
                              NULL, NULL);
    object_class_property_add(oc, "boot-pc", "uint32",
                              best1700_get_boot_vector, best1700_set_boot_vector,
                              NULL, NULL);
    object_class_property_add(oc, "boot-rom-size", "uint32",
                              best1700_get_boot_vector, best1700_set_boot_vector,
                              NULL, NULL);
    static const char * const layout_properties[] = {
        "ap-flash-base", "ap-code-offset", "ap-entry",
        "cp-flash-base", "cp-code-offset", "cp-entry",
        "bth-flash-base", "bth-code-offset", "bth-entry",
        "bth-nor-state-offset", "bth-nor-state-size",
        "tee-flash-base", "tee-code-offset", "tee-entry",
        "shared-base", "doorbell-base",
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(layout_properties); i++) {
        object_class_property_add(oc, layout_properties[i], "uint32",
                                  best1700_get_image_property,
                                  best1700_set_image_property, NULL, NULL);
    }
    object_class_property_add_str(oc, "profile-id", best1700_get_profile,
                                  best1700_set_profile);
    object_class_property_add_str(oc, "netdev", best1700_get_netdev,
                                  best1700_set_netdev);
    object_class_property_add_str(oc, "emmc-drive", best1700_get_emmc_drive,
                                  best1700_set_emmc_drive);
    object_class_property_add_bool(oc, "secure-boot", best1700_get_secure_boot,
                                   best1700_set_secure_boot);
    object_class_property_add_bool(oc, "bth-real-boot", best1700_get_bth_real_boot,
                                   best1700_set_bth_real_boot);
    object_class_property_add_bool(oc, "btc-real-boot", best1700_get_btc_real_boot,
                                   best1700_set_btc_real_boot);
    object_class_property_add(oc, "btc-cal-ref-hz", "uint32",
                              best1700_get_btc_frequency,
                              best1700_set_btc_frequency, NULL, NULL);
    object_class_property_add(oc, "btc-lpo-hz", "uint32",
                              best1700_get_btc_frequency,
                              best1700_set_btc_frequency, NULL, NULL);
    object_class_property_add(oc, "btc-cpudump-sample-ns", "uint32",
                              best1700_get_btc_cpudump_sample_ns,
                              best1700_set_btc_cpudump_sample_ns, NULL, NULL);
    object_class_property_add(oc, "btc-correction-ns", "uint32",
                              best1700_get_btc_correction_ns,
                              best1700_set_btc_correction_ns, NULL, NULL);
    object_class_property_add_str(oc, "bth-status", best1700_get_bth_status, NULL);
    object_class_property_add_bool(oc, "cp-real-boot", best1700_get_cp_real_boot,
                                   best1700_set_cp_real_boot);
    object_class_property_add_str(oc, "cp-status", best1700_get_cp_status, NULL);
    object_class_property_add_str(oc, "panel-read-responses",
                                  best1700_get_panel_reads,
                                  best1700_set_panel_reads);
    object_class_property_add(oc, "panel-te-pin", "uint32",
                              best1700_get_panel_te_pin,
                              best1700_set_panel_te_pin, NULL, NULL);
    object_class_property_add(oc, "lcdc-transfer-us", "uint32",
                              best1700_get_lcdc_transfer_us,
                              best1700_set_lcdc_transfer_us, NULL, NULL);
    object_class_property_add_str(oc, "cp-image", best1700_get_cp_image,
                                  best1700_set_cp_image);
    object_class_property_add_str(oc, "bth-image", best1700_get_bth_image,
                                  best1700_set_bth_image);
    object_class_property_add_str(oc, "bth-nor-state", best1700_get_bth_nor_state,
                                  best1700_set_bth_nor_state);
    object_class_property_add_str(oc, "tee-image", best1700_get_tee_image,
                                  best1700_set_tee_image);
    object_class_property_add_str(oc, "nor-image", best1700_get_nor_image,
                                  best1700_set_nor_image);
    object_class_property_add_str(oc, "audio-image", best1700_get_audio_image,
                                  best1700_set_audio_image);
    object_class_property_add_str(oc, "audio-endpoint-profile",
                                  best1700_get_audio_profile,
                                  best1700_set_audio_profile);
    object_class_property_add_str(oc, "audio-status", best1700_get_audio_status,
                                  NULL);
    object_class_property_add_str(oc, "core-status", best1700_get_core_status, NULL);
    object_class_property_add_str(oc, "ipc-status", best1700_get_ipc_status, NULL);
    object_class_property_add(oc, "display-frame", "uint32",
                              best1700_get_display_frame, NULL, NULL, NULL);
    object_class_property_add(oc, "charger-state", "MiBandChargerState",
                              best1700_get_charger_state,
                              best1700_set_charger_state, NULL, NULL);
    object_class_property_add_bool(oc, "ipc-reset", best1700_get_ipc_reset,
                                   best1700_set_ipc_reset);
}

static void best1700_instance_finalize(Object *obj)
{
    Best1700MachineState *s = MIBAND_BEST1700(obj);

    best1700_hifi4_free(s->hifi4);
    miband_gpu_cleanup(&s->gpu);
    best1700_btc_baseband_destroy(&s->btc_baseband);
    best1700_btc_cmu_destroy(&s->btc_cmu);
    if (s->btc_dma.timer) {
        best1700_dma_destroy(&s->btc_dma);
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_dma); i++) {
        if (s->bth_dma[i].timer) {
            best1700_dma_destroy(&s->bth_dma[i]);
        }
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(s->bth_spi); i++) {
        if (s->bth_spi[i].timer) {
            best1700_spi_destroy(&s->bth_spi[i]);
        }
    }
    if (s->bth_real_boot) {
        best1700_bth_power_destroy(&s->bth_power);
        qemu_free_irqs(s->bth_irq, G_N_ELEMENTS(s->bth_irq_level));
    }
    g_free(s->audio_endpoint_profile);
    miband_store_close(s->core[2].nor_store);
    g_free(s->bth_nor_state);
}

static const TypeInfo best1700_machine_type = {
    .name = TYPE_MIBAND_BEST1700,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Best1700MachineState),
    .instance_init = best1700_instance_init,
    .instance_finalize = best1700_instance_finalize,
    .class_init = best1700_machine_class_init,
    .interfaces = (InterfaceInfo[]) {
        { TYPE_IDAU_INTERFACE },
        { }
    },
};

static void best1700_machine_register_types(void)
{
    type_register_static(&best1700_machine_type);
}

type_init(best1700_machine_register_types)

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_best1700.inc"
