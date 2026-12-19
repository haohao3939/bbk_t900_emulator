#ifndef JZ4740_H
#define JZ4740_H

#include "mips32.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define JZ_RAM_SIZE (32u * 1024u * 1024u)
#define MAX_MMIO_LOG 512
#define SADC_TOUCH_Q_CAP 128

typedef struct {
    bool     down;
    uint16_t x_adc;
    uint16_t y_adc;
} SadcTouchEv;

typedef struct {
    uint32_t paddr;
    uint32_t reads;
    uint32_t writes;
    uint32_t last_pc;
    uint32_t last_val;
} MmioStat;

typedef struct {
    uint8_t *ram;
    MipsCpu *cpu;
    bool verbose_mmio;

    /* CPM (0x10000000) */
    uint32_t cpm_regs[0x80 / 4];

    /* INTC (0x10001000) */
    uint32_t intc_icsr;
    uint32_t intc_icmr;

    /* TCU (0x10002000) */
    uint32_t tcu_ter;
    uint32_t tcu_tfr;
    uint32_t tcu_tmr;
    uint32_t tcu_tsr;
    uint32_t tcu_tstr;
    uint32_t tcu_tdfr[8];
    uint32_t tcu_tdhr[8];
    uint32_t tcu_tcnt[8];
    uint32_t tcu_tcsr[8];
    uint32_t tcu_cyc_acc[8];

    /* RTC (0x10003000) */
    uint32_t rtc_regs[0x40 / 4];
    uint32_t rtc_tick_div;

    /* GPIO (0x10010000, 6 ports A..F) */
    uint32_t gpio_dat[6];
    uint32_t gpio_im[6];
    uint32_t gpio_pe[6];
    uint32_t gpio_fun[6];
    uint32_t gpio_sel[6];
    uint32_t gpio_dir[6];
    uint32_t gpio_trg[6];
    uint32_t gpio_flg[6];

    /* UART0 (0x10030000) */
    uint8_t uart_lcr;
    uint8_t uart_ier;
    uint8_t uart_fcr;
    uint8_t uart_mcr;
    uint8_t uart_dll;
    uint8_t uart_dlm;
    FILE *uart_log;
    uint64_t uart_bytes;

    /* I2C (0x10042000) & 74HC595 + 2x7 GPIO Matrix Keypad */
    uint32_t i2c_regs[0x40 / 4];
    uint8_t  i2c_dev_addr;
    uint8_t  i2c_reg_addr;
    uint8_t  i2c_tx_phase;
    bool     i2c_rx_mode;
    uint16_t pca9555_state;
    uint16_t pca9555_release_mask;
    uint32_t pca9555_release_cycles;
    uint8_t  hc595_shift;
    uint8_t  hc595_latch;
    uint16_t key_matrix_state; /* bits 0..13: active-low 2x7 matrix keys (1=released) */
    uint16_t key_release_mask;
    uint32_t key_release_cycles;
    uint32_t power_hold_cycles;

    /* AIC (0x10020000) + ICDC (0x100200A4..0x100200A8) & MSC0 (0x10021000) */
    uint32_t aic_regs[0xC0 / 4];
    uint8_t  icdc_regs[32];
    uint8_t  icdc_reg_addr;
    uint32_t msc_regs[0x40 / 4];

    /* SADC (0x10070000) */
    uint32_t sadc_regs[0x40 / 4];
    bool     touch_down;
    uint16_t touch_x_adc;
    uint16_t touch_y_adc;
    uint32_t touch_tick;
    uint8_t  sadc_tch_phase;
    uint8_t  sadc_burst_rem;
    SadcTouchEv sadc_q[SADC_TOUCH_Q_CAP];
    uint32_t sadc_q_r;
    uint32_t sadc_q_w;

    /* Generic MMIO backing for EMC/DMAC/UDC/LCDC/IPU */
    uint32_t emc_regs[0x200 / 4];
    uint32_t dmac_regs[0x400 / 4];
    uint32_t udc_regs[0x400 / 4];
    uint32_t lcdc_regs[0x100 / 4];
    uint32_t ipu_regs[0x80 / 4];
    uint64_t ipu_frames;

    /* Audio, Microphone & Logging */
    bool     audio_enabled;
    void    *audio;
    uint64_t audio_chunks;
    void    *mic;
    uint64_t mic_chunks;
    uint32_t dmac_audio_cycles[6];
    uint32_t dmac_mic_min_cycles[6];
    uint32_t audio_max_pending;
    void   (*log_fn)(const char *utf8_msg);

    /* Telemetry */
    MmioStat mmio_stats[MAX_MMIO_LOG];
    int mmio_stat_count;
} Jz4740Soc;

bool jz_init(Jz4740Soc *soc, MipsCpu *cpu, const char *uart_log_path, bool verbose_mmio);
void jz_destroy(Jz4740Soc *soc);
void jz_tick(Jz4740Soc *soc, uint32_t cycles);
uint8_t jz_get_ip_lines(Jz4740Soc *soc);
void jz_print_summary(Jz4740Soc *soc);
void jz_set_touch(Jz4740Soc *soc, bool down, int sx, int sy);
void jz_set_hw_key(Jz4740Soc *soc, uint32_t key, bool down, bool auto_release);
void jz_press_power_key(Jz4740Soc *soc, uint32_t hold_cycles);
bool jz_render_fb_bgra(Jz4740Soc *soc, uint32_t *out_bgra, uint32_t *out_w, uint32_t *out_h, uint64_t *out_nonzero);
bool jz_dump_fb_bmp(Jz4740Soc *soc, const char *bmp_path);
void jz_mic_request_permission(Jz4740Soc *soc);
int  jz_mic_self_test(Jz4740Soc *soc, uint32_t rate, uint32_t duration_ms);

uint8_t  jz_read8(void *bus, uint32_t vaddr);
uint16_t jz_read16(void *bus, uint32_t vaddr);
uint32_t jz_read32(void *bus, uint32_t vaddr);
void     jz_write8(void *bus, uint32_t vaddr, uint8_t val);
void     jz_write16(void *bus, uint32_t vaddr, uint16_t val);
void     jz_write32(void *bus, uint32_t vaddr, uint32_t val);

#endif /* JZ4740_H */
