#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>
#include "mips32.h"
#include "jz4740.h"
#include "jit_x64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOAD_VADDR 0x80004000u
#define LOAD_POFF  0x00004000u

static FILE *g_log_latest = NULL;

static void init_logs(void) {
    g_log_latest = fopen("emu.log", "wb");
    const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
    if (g_log_latest) fwrite(bom, 1, 3, g_log_latest);
}

static void flush_logs(void) {
    fflush(stdout);
    if (g_log_latest) fflush(g_log_latest);
}

static void close_logs(void) {
    flush_logs();
    if (g_log_latest) { fclose(g_log_latest); g_log_latest = NULL; }
}

static void log_utf8(const char *s) {
    if (!s || !*s) return;
    fputs(s, stdout);
    if (g_log_latest) fputs(s, g_log_latest);
}

static void log_gbk(const char *gbk_s) {
    if (!gbk_s || !*gbk_s) return;
    wchar_t wstack[1536];
    char ustack[3072];
    int wlen = MultiByteToWideChar(936, 0, gbk_s, -1, NULL, 0);
    if (wlen <= 0) { log_utf8(gbk_s); return; }
    wchar_t *wbuf = (wlen <= (int)(sizeof(wstack) / sizeof(wstack[0])))
        ? wstack : (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!wbuf) { log_utf8(gbk_s); return; }
    MultiByteToWideChar(936, 0, gbk_s, -1, wbuf, wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL, NULL);
    if (ulen > 0) {
        char *ubuf = (ulen <= (int)sizeof(ustack)) ? ustack : (char *)malloc((size_t)ulen);
        if (ubuf) {
            WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, ubuf, ulen, NULL, NULL);
            log_utf8(ubuf);
            if (ubuf != ustack) free(ubuf);
        }
    }
    if (wbuf != wstack) free(wbuf);
}

static uint32_t get_o32_arg(MipsCpu *cpu, int idx) {
    if (idx < 4) return cpu->gpr[4 + idx];
    return cpu->read32(cpu->bus, cpu->gpr[29] + (uint32_t)(idx * 4));
}

static void tap_printf(MipsCpu *cpu) {
    uint32_t fmt_va = cpu->gpr[4];
    char fmt[512];
    int n = 0;
    for (; n < (int)sizeof(fmt) - 1; n++) {
        uint8_t c = cpu->read8(cpu->bus, fmt_va + (uint32_t)n);
        fmt[n] = (char)c;
        if (c == 0) break;
    }
    fmt[n] = 0;
    if (strncmp(fmt, "jz47 put image with ipu", 23) == 0) return;

    char out[1536];
    int pos = 0;
    int arg_idx = 1;
    for (int i = 0; fmt[i] != 0 && pos < (int)sizeof(out) - 64; i++) {
        if (fmt[i] != '%') {
            out[pos++] = fmt[i];
            continue;
        }
        int j = i + 1;
        while (fmt[j] && (fmt[j] == '-' || fmt[j] == '+' || fmt[j] == ' ' || fmt[j] == '#' || fmt[j] == '0' ||
               (fmt[j] >= '0' && fmt[j] <= '9') || fmt[j] == '.' || fmt[j] == 'l' || fmt[j] == 'h')) {
            j++;
        }
        char conv = fmt[j];
        if (!conv) break;
        i = j;

        if (conv == '%') {
            out[pos++] = '%';
        } else if (conv == 's') {
            uint32_t sva = get_o32_arg(cpu, arg_idx++);
            if (sva == 0) {
                pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "(null)");
            } else {
                for (int k = 0; k < 512 && pos < (int)sizeof(out) - 4; k++) {
                    uint8_t ch = cpu->read8(cpu->bus, sva + (uint32_t)k);
                    if (ch == 0) break;
                    out[pos++] = (char)ch;
                }
            }
        } else if (conv == 'c') {
            out[pos++] = (char)get_o32_arg(cpu, arg_idx++);
        } else if (conv == 'd' || conv == 'i') {
            pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "%d", (int32_t)get_o32_arg(cpu, arg_idx++));
        } else if (conv == 'u') {
            pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "%u", get_o32_arg(cpu, arg_idx++));
        } else if (conv == 'x' || conv == 'X' || conv == 'p') {
            pos += snprintf(out + pos, sizeof(out) - (size_t)pos, (conv == 'X') ? "%X" : "%x", get_o32_arg(cpu, arg_idx++));
        } else {
            out[pos++] = conv;
        }
    }
    out[pos] = 0;
    log_gbk(out);
}

static FILE *g_disks[4] = {NULL, NULL, NULL, NULL};
static const char *g_disk_names[4] = {"disk_a.img", "disk_res.img", "disk_hide.img", "disk_3.img"};
static uint64_t g_nf_reads[4] = {0}, g_nf_writes[4] = {0};

static FILE *get_vdisk(uint32_t dev) {
    uint32_t d = (dev < 4) ? dev : 3;
    if (!g_disks[d]) {
        g_disks[d] = fopen(g_disk_names[d], "r+b");
        if (!g_disks[d]) g_disks[d] = fopen(g_disk_names[d], "w+b");
    }
    return g_disks[d];
}

static int vdisk_read(uint32_t dev, uint32_t lba, uint32_t count, Jz4740Soc *soc, MipsCpu *cpu, uint32_t buf_va) {
    FILE *f = get_vdisk(dev);
    if (!f || count == 0) return -1;
    uint32_t d = (dev < 4) ? dev : 3;
    uint64_t off = (uint64_t)lba * 512ULL;
    size_t total = (size_t)count * 512u;
    _fseeki64(f, (long long)off, SEEK_SET);

    if (buf_va >= 0x80000000u && buf_va < 0xC0000000u) {
        uint32_t p = buf_va & 0x1FFFFFFFu;
        if ((uint64_t)p + total <= JZ_RAM_SIZE) {
            size_t n = fread(soc->ram + p, 1, total, f);
            if (n < total) memset(soc->ram + p + n, 0, total - n);
            g_nf_reads[d] += count;
            return 0;
        }
    }
    uint8_t sec[512];
    for (uint32_t i = 0; i < count; i++) {
        size_t n = fread(sec, 1, 512, f);
        if (n < 512) memset(sec + n, 0, 512 - n);
        for (uint32_t b = 0; b < 512; b++) cpu->write8(cpu->bus, buf_va + i * 512u + b, sec[b]);
    }
    g_nf_reads[d] += count;
    return 0;
}

static int vdisk_write(uint32_t dev, uint32_t lba, uint32_t count, Jz4740Soc *soc, MipsCpu *cpu, uint32_t buf_va) {
    FILE *f = get_vdisk(dev);
    if (!f || count == 0) return -1;
    uint32_t d = (dev < 4) ? dev : 3;
    uint64_t off = (uint64_t)lba * 512ULL;
    size_t total = (size_t)count * 512u;
    _fseeki64(f, (long long)off, SEEK_SET);

    if (buf_va >= 0x80000000u && buf_va < 0xC0000000u) {
        uint32_t p = buf_va & 0x1FFFFFFFu;
        if ((uint64_t)p + total <= JZ_RAM_SIZE) {
            fwrite(soc->ram + p, 1, total, f);
            fflush(f);
            g_nf_writes[d] += count;
            return 0;
        }
    }
    uint8_t sec[512];
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t b = 0; b < 512; b++) sec[b] = cpu->read8(cpu->bus, buf_va + i * 512u + b);
        fwrite(sec, 1, 512, f);
    }
    fflush(f);
    g_nf_writes[d] += count;
    return 0;
}

static volatile LONG g_powering_off = 0;
static uint8_t g_last_saved_sysinfo[2048];
static bool    g_last_saved_valid = false;
static FILETIME g_last_sysinfo_mtime = {0, 0};
static bool     g_last_sysinfo_mtime_valid = false;

static bool get_sysinfo_mtime(FILETIME *out) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA("sysinfo.bin", GetFileExInfoStandard, &fad)) return false;
    *out = fad.ftLastWriteTime;
    return true;
}

static int sysinfo_read(MipsCpu *cpu, uint32_t buf_va) {
    FILE *f = fopen("sysinfo.bin", "rb");
    if (!f) return -1;
    uint8_t buf[2048];
    size_t n = fread(buf, 1, 2048, f);
    fclose(f);
    if (n != 2048) return -1;
    for (uint32_t i = 0; i < 2048; i++) cpu->write8(cpu->bus, buf_va + i, buf[i]);
    memcpy(g_last_saved_sysinfo, buf, 2048u);
    g_last_saved_valid = true;
    g_last_sysinfo_mtime_valid = get_sysinfo_mtime(&g_last_sysinfo_mtime);
    log_utf8("[HLE] SysInfo_Read <- sysinfo.bin (2048 bytes)\n");
    return 0;
}

static int sysinfo_write(MipsCpu *cpu, uint32_t buf_va) {
    uint8_t buf[2048];
    for (uint32_t i = 0; i < 2048; i++) buf[i] = cpu->read8(cpu->bus, buf_va + i);
    FILE *f = fopen("sysinfo.bin", "wb");
    if (!f) return -1;
    fwrite(buf, 1, 2048, f);
    fclose(f);
    memcpy(g_last_saved_sysinfo, buf, 2048u);
    g_last_saved_valid = true;
    g_last_sysinfo_mtime_valid = get_sysinfo_mtime(&g_last_sysinfo_mtime);
    log_utf8("[HLE] SysInfo_Write -> sysinfo.bin (2048 bytes)\n");
    return 0;
}

static volatile LONG g_gui_quit = 0;
static HWND g_main_hwnd = NULL;
static HWND g_keypad_hwnd = NULL;
static HWND g_board_hwnd = NULL;
static int  g_last_board_x = -1;
static int  g_last_board_y = -1;
static uint64_t g_udelay_skips = 0;
static uint64_t g_printf_calls = 0;
static BITMAPINFO g_lcd_bmi = {0};

#define WM_EMU_SET_TITLE (WM_APP + 1)

static CRITICAL_SECTION g_lcd_cs;
static uint32_t *g_lcd_front = NULL;
static char g_title_buf[128] = "BBK T900 Emulator (320x240)";

typedef enum {
    EMU_EV_KEY       = 1,
    EMU_EV_TOUCH     = 2,
    EMU_EV_BOARD     = 3,
    EMU_EV_POWER_OFF = 4,
} EmuInputType;

typedef struct {
    EmuInputType type;
    uint32_t     a;
    int          b;
    int          c;
    bool         log_ev;
} EmuInputEvent;

#define EMU_INPUT_Q_CAP 256
static CRITICAL_SECTION g_input_cs;
static EmuInputEvent g_input_q[EMU_INPUT_Q_CAP];
static uint32_t g_input_q_r = 0;
static uint32_t g_input_q_w = 0;
static bool g_input_sync_ready = false;

static void enqueue_input_event(EmuInputEvent ev) {
    if (!g_input_sync_ready) return;
    EnterCriticalSection(&g_input_cs);
    uint32_t nxt = (g_input_q_w + 1u) & (EMU_INPUT_Q_CAP - 1u);
    if (nxt == g_input_q_r) {
        if (ev.type == EMU_EV_TOUCH && !ev.log_ev && ev.a != 0u) {
            uint32_t prev = (g_input_q_w - 1u) & (EMU_INPUT_Q_CAP - 1u);
            if (g_input_q[prev].type == EMU_EV_TOUCH && g_input_q[prev].a != 0u) {
                g_input_q[prev].b = ev.b;
                g_input_q[prev].c = ev.c;
                LeaveCriticalSection(&g_input_cs);
                return;
            }
        }
        g_input_q_r = (g_input_q_r + 1u) & (EMU_INPUT_Q_CAP - 1u);
    }
    g_input_q[g_input_q_w] = ev;
    g_input_q_w = nxt;
    LeaveCriticalSection(&g_input_cs);
}

static void enqueue_t900_key(uint32_t key, bool down, bool also_up) {
    EmuInputEvent ev = { EMU_EV_KEY, key, down ? 1 : 0, also_up ? 1 : 0, false };
    enqueue_input_event(ev);
}

static void enqueue_t900_touch(bool down, int sx, int sy, bool log_ev) {
    EmuInputEvent ev = { EMU_EV_TOUCH, down ? 1u : 0u, sx, sy, log_ev };
    enqueue_input_event(ev);
}

static void enqueue_t900_board(int bx, int by) {
    EmuInputEvent ev = { EMU_EV_BOARD, 0u, bx, by, true };
    enqueue_input_event(ev);
}

static void enqueue_power_off(void) {
    EmuInputEvent ev = { EMU_EV_POWER_OFF, 0u, 0, 0, true };
    enqueue_input_event(ev);
}

static uint32_t g_overlay_key_q[16];
static int g_overlay_key_r = 0;
static int g_overlay_key_w = 0;

static void overlay_key_clear(void) {
    g_overlay_key_r = 0;
    g_overlay_key_w = 0;
}

static void overlay_key_push(uint32_t code) {
    int nxt = (g_overlay_key_w + 1) & 15;
    if (nxt != g_overlay_key_r) {
        g_overlay_key_q[g_overlay_key_w] = code;
        g_overlay_key_w = nxt;
    }
}

static bool overlay_key_pop(uint32_t *out) {
    if (g_overlay_key_r == g_overlay_key_w) return false;
    *out = g_overlay_key_q[g_overlay_key_r];
    g_overlay_key_r = (g_overlay_key_r + 1) & 15;
    return true;
}

static void toggle_helper_window(HWND target) {
    if (!target) return;
    if (IsWindowVisible(target)) {
        ShowWindow(target, SW_HIDE);
    } else {
        ShowWindow(target, SW_SHOW);
        SetForegroundWindow(target);
    }
}

static inline uint32_t ram_r32(const Jz4740Soc *soc, uint32_t paddr) {
    uint32_t v = 0;
    if (paddr + 4 <= JZ_RAM_SIZE) memcpy(&v, soc->ram + paddr, 4);
    return v;
}

static inline void ram_w32(Jz4740Soc *soc, uint32_t paddr, uint32_t v) {
    if (paddr + 4 <= JZ_RAM_SIZE) memcpy(soc->ram + paddr, &v, 4);
}

static bool post_gui_msg(Jz4740Soc *soc, uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    if (!soc || !soc->ram) return false;
    const uint32_t q_pa = 0x00A7A7F0u;
    uint32_t pmsg     = ram_r32(soc, q_pa + 0x10u) & 0x1FFFFFFFu;
    uint32_t len      = ram_r32(soc, q_pa + 0x14u);
    uint32_t readpos  = ram_r32(soc, q_pa + 0x18u);
    uint32_t writepos = ram_r32(soc, q_pa + 0x1Cu);
    if (pmsg == 0 || len == 0 || len > 1024u || writepos >= len) return false;
    if ((uint64_t)pmsg + (uint64_t)len * 28u > JZ_RAM_SIZE) return false;
    uint32_t next_w = (writepos + 1u < len) ? (writepos + 1u) : 0u;
    if (next_w == readpos) return false;

    uint32_t slot_pa = pmsg + writepos * 28u;
    ram_w32(soc, slot_pa + 0x00u, hwnd);
    ram_w32(soc, slot_pa + 0x04u, msg);
    ram_w32(soc, slot_pa + 0x08u, wparam);
    ram_w32(soc, slot_pa + 0x0Cu, lparam);
    ram_w32(soc, q_pa + 0x1Cu, next_w);

    uint32_t dw_state = ram_r32(soc, q_pa + 0x00u);
    ram_w32(soc, q_pa + 0x00u, dw_state | 0x40000000u);
    return true;
}

static int map_vk_to_t900_key(WPARAM wp) {
    switch (wp) {
    case VK_UP:     return 0x00; /* 音量+ */
    case VK_DOWN:   return 0x04; /* 音量- */
    case VK_RETURN:
    case VK_SPACE:  return 0x06; /* 复读 */
    case VK_ESCAPE:
    case VK_BACK:
    case 'M':       return 0x0D; /* 面板 */
    case 'B':       return 0x09; /* 选书 */
    case '1':       return 0x05; /* 学习 */
    case '2':       return 0x0A; /* 听课文 */
    case '3':       return 0x0B; /* 听写 */
    case '4':       return 0x03; /* 背单词 */
    case '5':       return 0x01; /* 测验 */
    case '6':       return 0x0C; /* 发音练习 */
    case '7':       return 0x02; /* 早晚听 */
    case '8':       return 0x07; /* 家长助手 */
    default:        return -1;
    }
}

static void inject_t900_key(Jz4740Soc *soc, uint32_t key, bool down, bool also_up) {
    if (!soc) return;
    if (down) {
        overlay_key_push(key);
        char kbuf[96];
        snprintf(kbuf, sizeof(kbuf), "[KEY] DOWN code=0x%02X\n", key);
        log_utf8(kbuf);
    }
    if (key < 14u) {
        /* Real T900 hardware keypad via 74HC595 + 2x7 GPIO matrix -> g_SysEventQ */
        jz_set_hw_key(soc, key, down, also_up);
    } else {
        /* Fallback for CLI debug key injection */
        if (down) {
            post_gui_msg(soc, 0, 0x0010u, key, 0);
            if (also_up) post_gui_msg(soc, 0, 0x0012u, key, 0);
        } else {
            post_gui_msg(soc, 0, 0x0012u, key, 0);
        }
    }
}

static void inject_t900_touch(Jz4740Soc *soc, bool down, int sx, int sy) {
    if (!soc) return;
    if (sx < 0) sx = 0; if (sx > 319) sx = 319;
    if (sy < 0) sy = 0; if (sy > 239) sy = 239;
    jz_set_touch(soc, down, sx, sy);
}

#define BOARD_COLS     54
#define BOARD_ROWS     72
#define BOARD_SPLIT_X  27
#define BOARD_PAGE_W   374
#define BOARD_CANVAS_W (BOARD_PAGE_W * 2) /* 748 */
#define BOARD_CANVAS_H 500
#define BOARD_STATUS_H 28

/* Clean linear 54x72 grid geometry: 27*13 = 351 px per page, 72*6 = 432 px tall */
#define BOARD_CELL_W   13
#define BOARD_CELL_H   6
#define BOARD_L_X0     14
#define BOARD_R_X0     383
#define BOARD_GRID_Y0  34
#define BOARD_PAGE_GW  (BOARD_SPLIT_X * BOARD_CELL_W) /* 351 */
#define BOARD_GRID_GH  (BOARD_ROWS * BOARD_CELL_H)    /* 432 */

static void board_px_to_xy(int px, int py, int *out_bx, int *out_by) {
    int bx, by;
    if (px < BOARD_PAGE_W) {
        bx = (px - BOARD_L_X0) / BOARD_CELL_W;
        if (px < BOARD_L_X0) bx = 0;
        if (bx < 0) bx = 0;
        if (bx >= BOARD_SPLIT_X) bx = BOARD_SPLIT_X - 1;
    } else {
        int lx = (px - BOARD_R_X0) / BOARD_CELL_W;
        if (px < BOARD_R_X0) lx = 0;
        if (lx < 0) lx = 0;
        if (lx >= BOARD_SPLIT_X) lx = BOARD_SPLIT_X - 1;
        bx = BOARD_SPLIT_X + lx;
    }
    by = (py - BOARD_GRID_Y0) / BOARD_CELL_H;
    if (py < BOARD_GRID_Y0) by = 0;
    if (by < 0) by = 0;
    if (by >= BOARD_ROWS) by = BOARD_ROWS - 1;
    *out_bx = bx;
    *out_by = by;
}

static void board_xy_to_px(int bx, int by, int *out_px, int *out_py) {
    if (bx < 0) bx = 0; if (bx >= BOARD_COLS) bx = BOARD_COLS - 1;
    if (by < 0) by = 0; if (by >= BOARD_ROWS) by = BOARD_ROWS - 1;
    if (bx < BOARD_SPLIT_X) {
        *out_px = BOARD_L_X0 + bx * BOARD_CELL_W + BOARD_CELL_W / 2;
    } else {
        *out_px = BOARD_R_X0 + (bx - BOARD_SPLIT_X) * BOARD_CELL_W + BOARD_CELL_W / 2;
    }
    *out_py = BOARD_GRID_Y0 + by * BOARD_CELL_H + BOARD_CELL_H / 2;
}

static void board_rect_to_px(int x0, int y0, int x1, int y1, RECT *out_rc) {
    int base_x = (x0 < BOARD_SPLIT_X) ? BOARD_L_X0 : (BOARD_R_X0 - BOARD_SPLIT_X * BOARD_CELL_W);
    out_rc->left   = base_x + x0 * BOARD_CELL_W;
    out_rc->top    = BOARD_GRID_Y0 + y0 * BOARD_CELL_H;
    out_rc->right  = base_x + (x1 + 1) * BOARD_CELL_W;
    out_rc->bottom = BOARD_GRID_Y0 + (y1 + 1) * BOARD_CELL_H;
}

typedef struct {
    int x0, y0, x1, y1;
} BoardSubRect;

typedef struct {
    int rcnt;
    BoardSubRect rects[3];
    const wchar_t *label;
    COLORREF fill;
    COLORREF border;
    COLORREF text;
} BoardZoneSpec;

/* T900 firmware-exact 54x72 recognition zones (sec0_kernel.bin 0x800AF91C..0x800B00FC) */
static const BoardZoneSpec g_t900_zones[] = {
    /* Left page (X = 0..26): 标题语音 + 学习与娱乐功能区 */
    { 2, {{  0,  4,  3,  5}, {  0,  6,  2,  9}}, L"\u82F1\u8BED",                             RGB(244, 248, 255), RGB(120, 165, 225), RGB( 40,  75, 130) },
    { 3, {{  5,  4,  8,  5}, {  4,  5,  9,  9}, {  3, 10, 10, 20}}, L"\u5B57\u6BCD\u5B66\u4E60", RGB(232, 243, 255), RGB( 74, 134, 210), RGB( 25,  65, 120) },
    { 2, {{ 11,  0, 17,  4}, { 11,  5, 16, 15}}, L"\u97F3\u6807\u5B66\u4E60",                 RGB(236, 248, 240), RGB( 68, 160, 105), RGB( 25,  85,  48) },
    { 1, {{ 18,  4, 25, 19}}, L"\u5355\u8BCD\u76F4\u62FC\u6CD5",                             RGB(244, 238, 255), RGB(128,  96, 198), RGB( 65,  40, 120) },
    { 1, {{  0, 21,  4, 24}}, L"\u8BED\u6587",                                               RGB(255, 250, 238), RGB(214, 165,  90), RGB(120,  78,  20) },
    { 1, {{  1, 25,  8, 40}}, L"\u62FC\u97F3\u5B66\u4E60",                                   RGB(255, 246, 230), RGB(214, 146,  48), RGB(120,  72,  14) },
    { 1, {{  9, 23, 15, 36}}, L"\u8BD7\u8BCD\u6B23\u8D4F",                                   RGB(255, 238, 242), RGB(208,  92, 118), RGB(125,  32,  56) },
    { 1, {{ 16, 21, 20, 29}}, L"\u6570\u5B66",                                               RGB(242, 250, 252), RGB( 96, 174, 190), RGB( 30,  90, 105) },
    { 3, {{ 21, 27, 25, 36}, { 19, 30, 21, 37}, { 16, 35, 25, 41}}, L"\u901F\u7B97\u7EC3\u4E60", RGB(232, 247, 250), RGB( 56, 154, 174), RGB( 20,  82,  96) },
    { 1, {{  0, 43,  6, 47}}, L"\u5C0F\u98DE\u673A",                                         RGB(255, 248, 242), RGB(212, 140,  92), RGB(128,  65,  24) },
    { 1, {{  8, 42, 22, 46}}, L"\u8DA3\u5473\u77E5\u8BC6",                                   RGB(245, 246, 255), RGB(130, 140, 210), RGB( 52,  60, 130) },
    { 1, {{  0, 52,  6, 67}}, L"\u89C6\u9891\u8F85\u5BFC",                                   RGB(255, 242, 232), RGB(212, 112,  62), RGB(128,  52,  18) },
    { 1, {{  8, 47, 15, 61}}, L"\u513F\u6B4C\u00B7\u6545\u4E8B",                             RGB(240, 242, 255), RGB( 96, 108, 206), RGB( 42,  52, 128) },
    { 1, {{ 16, 47, 24, 61}}, L"\u52A8\u6F2B\u4E92\u52A8",                                   RGB(238, 248, 246), RGB( 64, 156, 140), RGB( 24,  86,  76) },
    { 1, {{  7, 66, 11, 71}}, L"\u7CFB\u7EDF\n\u8BBE\u7F6E",                                 RGB(238, 240, 244), RGB(118, 128, 144), RGB( 52,  58,  68) },
    /* Right page top (X = 27..53): 互动乐园与智勇大闯关 */
    { 1, {{ 36,  0, 46,  3}}, L"\u4E92\u52A8\u4E50\u56ED",                                   RGB(244, 248, 255), RGB(120, 165, 225), RGB( 40,  75, 130) },
    { 1, {{ 29,  4, 36, 18}}, L"\u667A\u52C7\u5927\u95EF\u5173",                             RGB(232, 243, 255), RGB( 74, 134, 210), RGB( 25,  65, 120) },
    { 2, {{ 39,  5, 43, 18}, { 43, 10, 46, 18}}, L"\u521D\u7EA7",                             RGB(236, 248, 240), RGB( 68, 160, 105), RGB( 25,  85,  48) },
    { 1, {{ 51,  0, 53, 17}}, L"\u77E5\n\u8BC6\n\u95EE\n\u7B54",                             RGB(252, 242, 248), RGB(192, 108, 152), RGB(115,  38,  78) },
    { 2, {{ 45, 19, 49, 31}, { 48, 22, 53, 34}}, L"\u4E2D\u7EA7",                             RGB(244, 238, 255), RGB(128,  96, 198), RGB( 65,  40, 120) },
    { 2, {{ 32, 19, 36, 36}, { 36, 26, 44, 37}}, L"\u9AD8\u7EA7",                             RGB(255, 246, 230), RGB(214, 146,  48), RGB(120,  72,  14) },
};

/* Right page bottom dictionary control bar (X=31..53, Y=39..47, sec0_kernel.bin 0x800AFFEC & 0x800A3914) */
static const BoardZoneSpec g_t900_dict_bar[] = {
    { 1, {{ 31, 39, 36, 46}}, L"\u8BCD\u5178\nDictionary",               RGB(238, 244, 252), RGB(105, 142, 195), RGB( 32,  58,  98) },
    { 1, {{ 37, 39, 40, 47}}, L"\u82F1\u6C49\u8BCD\u5178\n\u6709\u58F0\u7248", RGB(238, 244, 252), RGB(105, 142, 195), RGB( 32,  58,  98) },
    { 1, {{ 42, 39, 44, 46}}, L"\u6C49\u5B57\n\u63CF\u7EA2\n\u8BCD\u5178", RGB(238, 244, 252), RGB(105, 142, 195), RGB( 32,  58,  98) },
    { 1, {{ 46, 39, 48, 46}}, L"\u52A8\u6F2B\n\u8BCD\u5178",             RGB(238, 244, 252), RGB(105, 142, 195), RGB( 32,  58,  98) },
    { 1, {{ 50, 39, 53, 46}}, L"\u8BCD\u5178\n\u5217\u8868",             RGB(238, 244, 252), RGB(105, 142, 195), RGB( 32,  58,  98) },
};

typedef struct {
    int x0, y0, x1, y1;
    const wchar_t *label;
} BoardKeySpec;

/* Exact 37-key dictionary keyboard from sec0_kernel.bin (0x80539000..0x80539070) */
static const BoardKeySpec g_t900_dict_keys[] = {
    {31,49,32,52,L"Q"}, {33,49,34,52,L"W"}, {35,49,36,52,L"E"}, {37,49,38,52,L"R"}, {39,49,40,52,L"T"},
    {41,49,42,52,L"Y"}, {43,49,44,52,L"U"}, {45,49,46,52,L"I"}, {47,49,48,52,L"O"}, {49,49,50,52,L"P"},
    {51,49,53,57,L"\u9000\u683C"},
    {31,54,32,57,L"A"}, {33,54,34,57,L"S"}, {35,54,36,57,L"D"}, {37,54,38,57,L"F"}, {39,54,40,57,L"G"},
    {41,54,42,57,L"H"}, {43,54,44,57,L"J"}, {45,54,46,57,L"K"}, {47,54,48,57,L"L"}, {49,54,50,57,L","},
    {31,59,32,62,L"Z"}, {33,59,34,62,L"X"}, {35,59,36,62,L"C"}, {37,59,38,62,L"V"}, {39,59,40,62,L"B"},
    {41,59,42,62,L"N"}, {43,59,44,62,L"M"}, {45,59,46,62,L"\u25B2"}, {47,59,48,62,L"."},
    {49,59,53,67,L"\u786E\u8BA4"},
    {31,64,34,67,L"\u6E05\u9664"}, {35,64,40,67,L"\u7A7A\u683C"}, {41,64,42,67,L"-"},
    {43,64,44,67,L"\u25C0"}, {45,64,46,67,L"\u25BC"}, {47,64,48,67,L"\u25B6"},
};

static bool hit_zone_spec(const BoardZoneSpec *z, int bx, int by) {
    for (int r = 0; r < z->rcnt; r++) {
        if (bx >= z->rects[r].x0 && bx <= z->rects[r].x1 &&
            by >= z->rects[r].y0 && by <= z->rects[r].y1) {
            return true;
        }
    }
    return false;
}

static const wchar_t *find_t900_zone_name(int bx, int by) {
    for (size_t i = 0; i < sizeof(g_t900_zones) / sizeof(g_t900_zones[0]); i++) {
        if (hit_zone_spec(&g_t900_zones[i], bx, by)) return g_t900_zones[i].label;
    }
    for (size_t i = 0; i < sizeof(g_t900_dict_bar) / sizeof(g_t900_dict_bar[0]); i++) {
        if (hit_zone_spec(&g_t900_dict_bar[i], bx, by)) return g_t900_dict_bar[i].label;
    }
    for (size_t i = 0; i < sizeof(g_t900_dict_keys) / sizeof(g_t900_dict_keys[0]); i++) {
        if (bx >= g_t900_dict_keys[i].x0 && bx <= g_t900_dict_keys[i].x1 &&
            by >= g_t900_dict_keys[i].y0 && by <= g_t900_dict_keys[i].y1) {
            return g_t900_dict_keys[i].label;
        }
    }
    return NULL;
}

static bool sync_external_sysinfo_if_modified(Jz4740Soc *soc) {
    if (!soc || !soc->ram || !g_last_sysinfo_mtime_valid) return false;
    if (memcmp(soc->ram + 0x00A71730u, "EEBBK_T900", 10) != 0) return false;

    FILETIME cur_mt;
    if (!get_sysinfo_mtime(&cur_mt)) return false;
    if (CompareFileTime(&cur_mt, &g_last_sysinfo_mtime) <= 0) return false;

    FILE *f = fopen("sysinfo.bin", "rb");
    if (!f) return false;
    uint8_t disk[2048];
    size_t n = fread(disk, 1, 2048u, f);
    fclose(f);
    if (n != 2048u || memcmp(disk + 0x490u, "EEBBK_T900", 10) != 0) return false;

    g_last_sysinfo_mtime = cur_mt;
    if (memcmp(disk + 0x3F8u, g_last_saved_sysinfo + 0x3F8u, 136u) != 0) {
        memcpy(soc->ram + 0x00A712A0u + 0x3F8u, disk + 0x3F8u, 136u);
        uint8_t *live_pet = soc->ram + 0x006959A0u;
        bool pet_active = false;
        for (uint32_t i = 0; i < 136u; i++) {
            if (live_pet[i] != 0) { pet_active = true; break; }
        }
        if (pet_active) {
            memcpy(live_pet, disk + 0x3F8u, 20u);
        }
        memcpy(g_last_saved_sysinfo + 0x3F8u, disk + 0x3F8u, 136u);
        log_utf8("[HOT-SYNC] External sysinfo.bin modified -> reloaded PetInfo into RAM\n");
        return true;
    }
    return false;
}

static bool autosave_sysinfo_if_dirty(Jz4740Soc *soc, const char *reason) {
    if (!soc || !soc->ram) return false;
    if (memcmp(soc->ram + 0x00A71730u, "EEBBK_T900", 10) != 0) {
        return false; /* Firmware has not initialized g_sysinfoAdmin yet */
    }
    sync_external_sysinfo_if_modified(soc);

    uint8_t cur[2048];
    memcpy(cur, soc->ram + 0x00A712A0u, 2048u);

    /* Overlay live g_Petuseinfo (0x806959A0, 136 bytes) if active */
    const uint8_t *live_pet = soc->ram + 0x006959A0u;
    bool pet_active = false;
    for (uint32_t i = 0; i < 136u; i++) {
        if (live_pet[i] != 0) { pet_active = true; break; }
    }
    if (pet_active) {
        memcpy(cur + 0x3F8u, live_pet, 136u);
    }

    if (!g_last_saved_valid) {
        memcpy(g_last_saved_sysinfo, cur, 2048u);
        g_last_saved_valid = true;
        FILE *chk = fopen("sysinfo.bin", "rb");
        if (chk) {
            fclose(chk);
            g_last_sysinfo_mtime_valid = get_sysinfo_mtime(&g_last_sysinfo_mtime);
            return false;
        }
    } else if (memcmp(cur, g_last_saved_sysinfo, 2048u) == 0) {
        return false;
    }

    bool wrote = false;
    FILE *ftmp = fopen("sysinfo.bin.tmp", "wb");
    if (ftmp) {
        size_t nw = fwrite(cur, 1, 2048u, ftmp);
        fclose(ftmp);
        if (nw == 2048u && MoveFileExA("sysinfo.bin.tmp", "sysinfo.bin", MOVEFILE_REPLACE_EXISTING)) {
            wrote = true;
        } else {
            remove("sysinfo.bin.tmp");
        }
    }
    if (!wrote) {
        FILE *f = fopen("sysinfo.bin", "wb");
        if (!f) return false;
        size_t nw = fwrite(cur, 1, 2048u, f);
        fclose(f);
        if (nw != 2048u) return false;
    }

    memcpy(g_last_saved_sysinfo, cur, 2048u);
    g_last_sysinfo_mtime_valid = get_sysinfo_mtime(&g_last_sysinfo_mtime);
    char sbuf[160];
    snprintf(sbuf, sizeof(sbuf), "[AUTO-SAVE] Data modified -> saved sysinfo.bin (%s)\n", reason ? reason : "live");
    log_utf8(sbuf);
    return true;
}

static void inject_t900_board(Jz4740Soc *soc, int bx, int by) {
    if (!soc) return;
    if (bx < 0) bx = 0; if (bx >= BOARD_COLS) bx = BOARD_COLS - 1;
    if (by < 0) by = 0; if (by >= BOARD_ROWS) by = BOARD_ROWS - 1;
    uint32_t active_hwnd = ram_r32(soc, 0x00675554u);
    if (active_hwnd == 0) active_hwnd = ram_r32(soc, 0x00675550u);
    uint32_t wp = ((uint32_t)bx << 16) | ((uint32_t)by & 0xFFFFu);
    ram_w32(soc, 0x00675450u, wp);
    post_gui_msg(soc, active_hwnd, 0x07F0u, wp, 0);
    const char *side = (bx < BOARD_SPLIT_X) ? "left" : "right";
    char bbuf[128];
    snprintf(bbuf, sizeof(bbuf), "[BOARD] CLICK side=%s pos=(%d,%d) hwnd=0x%08X wParam=0x%08X\n",
             side, bx, by, active_hwnd, wp);
    log_utf8(bbuf);
}

static void drain_input_events(Jz4740Soc *soc) {
    if (!g_input_sync_ready || !soc) return;
    for (;;) {
        EmuInputEvent batch[64];
        int cnt = 0;
        EnterCriticalSection(&g_input_cs);
        while (g_input_q_r != g_input_q_w && cnt < 64) {
            batch[cnt++] = g_input_q[g_input_q_r];
            g_input_q_r = (g_input_q_r + 1u) & (EMU_INPUT_Q_CAP - 1u);
        }
        LeaveCriticalSection(&g_input_cs);
        if (cnt == 0) break;

        for (int i = 0; i < cnt; i++) {
            const EmuInputEvent *ev = &batch[i];
            if (ev->type == EMU_EV_KEY) {
                inject_t900_key(soc, ev->a, ev->b != 0, ev->c != 0);
            } else if (ev->type == EMU_EV_TOUCH) {
                bool down = (ev->a != 0u);
                inject_t900_touch(soc, down, ev->b, ev->c);
                if (ev->log_ev) {
                    char tbuf[128];
                    snprintf(tbuf, sizeof(tbuf),
                             down ? "\n[TOUCH] DOWN screen=(%d,%d)\n" : "[TOUCH] UP screen=(%d,%d)\n",
                             ev->b, ev->c);
                    log_utf8(tbuf);
                }
            } else if (ev->type == EMU_EV_BOARD) {
                inject_t900_board(soc, ev->b, ev->c);
            } else if (ev->type == EMU_EV_POWER_OFF) {
                log_utf8("[POWER] Power-off button pressed (holding PB31 LOW)\n");
                autosave_sysinfo_if_dirty(soc, "pre-poweroff");
                jz_press_power_key(soc, 800000000u);
            }
        }
    }
}

static void draw_board_zone_box(HDC hdc, const BoardZoneSpec *z, HFONT font) {
    RECT rc_union = {0};
    HRGN rgn = NULL;
    for (int i = 0; i < z->rcnt; i++) {
        RECT r;
        board_rect_to_px(z->rects[i].x0, z->rects[i].y0, z->rects[i].x1, z->rects[i].y1, &r);
        r.left += 1; r.top += 1; r.right -= 1; r.bottom -= 1;
        if (i == 0) {
            rc_union = r;
            rgn = CreateRectRgnIndirect(&r);
        } else {
            if (r.left < rc_union.left) rc_union.left = r.left;
            if (r.top < rc_union.top) rc_union.top = r.top;
            if (r.right > rc_union.right) rc_union.right = r.right;
            if (r.bottom > rc_union.bottom) rc_union.bottom = r.bottom;
            HRGN sub = CreateRectRgnIndirect(&r);
            CombineRgn(rgn, rgn, sub, RGN_OR);
            DeleteObject(sub);
        }
    }
    if (!rgn) return;

    HBRUSH fill_br = CreateSolidBrush(z->fill);
    HBRUSH bord_br = CreateSolidBrush(z->border);
    FillRgn(hdc, rgn, fill_br);
    FrameRgn(hdc, rgn, bord_br, 1, 1);
    DeleteObject(fill_br);
    DeleteObject(bord_br);
    DeleteObject(rgn);

    /* Use the largest sub-rect for centered label placement so L-shaped zones stay readable */
    RECT tr = {0};
    int best_area = -1;
    for (int i = 0; i < z->rcnt; i++) {
        RECT r;
        board_rect_to_px(z->rects[i].x0, z->rects[i].y0, z->rects[i].x1, z->rects[i].y1, &r);
        int area = (r.right - r.left) * (r.bottom - r.top);
        if (area > best_area) {
            best_area = area;
            tr = r;
        }
    }
    tr.left += 2; tr.top += 2; tr.right -= 2; tr.bottom -= 2;

    HGDIOBJ old_f = SelectObject(hdc, font);
    SetTextColor(hdc, z->text);
    SIZE sz = {0};
    int lines = 1;
    for (const wchar_t *p = z->label; *p; p++) {
        if (*p == L'\n') lines++;
    }
    GetTextExtentPoint32W(hdc, L"A", 1, &sz);
    int th = sz.cy * lines;
    int rh = tr.bottom - tr.top;
    if (rh > th) {
        tr.top += (rh - th) / 2;
    }
    DrawTextW(hdc, z->label, -1, &tr, DT_CENTER | DT_WORDBREAK);
    SelectObject(hdc, old_f);
}

static void draw_board_window(HWND hwnd, HDC hdc) {
    RECT client = {0};
    GetClientRect(hwnd, &client);
    int cw = client.right - client.left;
    int ch = client.bottom - client.top;
    if (cw <= 0 || ch <= 0) return;

    HDC memdc = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ old_bmp = SelectObject(memdc, bmp);

    HBRUSH bg_brush = CreateSolidBrush(RGB(236, 239, 244));
    FillRect(memdc, &client, bg_brush);
    DeleteObject(bg_brush);

    int split_px = BOARD_PAGE_W; /* 374 */

    /* Book page surfaces */
    RECT left_rc  = {BOARD_L_X0, BOARD_GRID_Y0, BOARD_L_X0 + BOARD_PAGE_GW, BOARD_GRID_Y0 + BOARD_GRID_GH};
    RECT right_rc = {BOARD_R_X0, BOARD_GRID_Y0, BOARD_R_X0 + BOARD_PAGE_GW, BOARD_GRID_Y0 + BOARD_GRID_GH};
    HBRUSH paper_brush = CreateSolidBrush(RGB(252, 251, 247));
    FillRect(memdc, &left_rc, paper_brush);
    FillRect(memdc, &right_rc, paper_brush);
    DeleteObject(paper_brush);

    /* Book spine divider */
    RECT spine_rc = {BOARD_L_X0 + BOARD_PAGE_GW, BOARD_GRID_Y0, BOARD_R_X0, BOARD_GRID_Y0 + BOARD_GRID_GH};
    HBRUSH spine_brush = CreateSolidBrush(RGB(218, 223, 230));
    FillRect(memdc, &spine_rc, spine_brush);
    DeleteObject(spine_brush);

    /* Subtle 54x72 electromagnetic grid inside left and right pages */
    HPEN grid_pen  = CreatePen(PS_SOLID, 1, RGB(240, 241, 244));
    HPEN major_pen = CreatePen(PS_SOLID, 1, RGB(224, 228, 234));
    HGDIOBJ old_gpen = SelectObject(memdc, grid_pen);
    for (int col = 1; col < BOARD_SPLIT_X; col++) {
        SelectObject(memdc, (col % 5 == 0) ? major_pen : grid_pen);
        int lx = BOARD_L_X0 + col * BOARD_CELL_W;
        MoveToEx(memdc, lx, BOARD_GRID_Y0, NULL);
        LineTo(memdc, lx, BOARD_GRID_Y0 + BOARD_GRID_GH);
        int rx = BOARD_R_X0 + col * BOARD_CELL_W;
        MoveToEx(memdc, rx, BOARD_GRID_Y0, NULL);
        LineTo(memdc, rx, BOARD_GRID_Y0 + BOARD_GRID_GH);
    }
    for (int row = 1; row < BOARD_ROWS; row++) {
        SelectObject(memdc, (row % 5 == 0) ? major_pen : grid_pen);
        int y = BOARD_GRID_Y0 + row * BOARD_CELL_H;
        MoveToEx(memdc, BOARD_L_X0, y, NULL);
        LineTo(memdc, BOARD_L_X0 + BOARD_PAGE_GW, y);
        MoveToEx(memdc, BOARD_R_X0, y, NULL);
        LineTo(memdc, BOARD_R_X0 + BOARD_PAGE_GW, y);
    }
    SelectObject(memdc, old_gpen);
    DeleteObject(grid_pen);
    DeleteObject(major_pen);

    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HFONT small_font = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HFONT key_font = CreateFontW(-10, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HGDIOBJ old_font = SelectObject(memdc, font);
    SetBkMode(memdc, TRANSPARENT);

    /* T900 recognition-zone boxes (left & right top) */
    for (size_t i = 0; i < sizeof(g_t900_zones) / sizeof(g_t900_zones[0]); i++) {
        draw_board_zone_box(memdc, &g_t900_zones[i], small_font ? small_font : font);
    }

    /* Dictionary recognition-zone outer frame (X=31..53, Y=39..67) */
    RECT dict_rc;
    board_rect_to_px(31, 39, 53, 67, &dict_rc);
    HPEN dict_pen = CreatePen(PS_SOLID, 1, RGB(145, 162, 188));
    HBRUSH dict_bg = CreateSolidBrush(RGB(246, 248, 252));
    HGDIOBJ old_dpen = SelectObject(memdc, dict_pen);
    HGDIOBJ old_dbr  = SelectObject(memdc, dict_bg);
    RoundRect(memdc, dict_rc.left - 2, dict_rc.top - 2, dict_rc.right + 2, dict_rc.bottom + 2, 6, 6);
    SelectObject(memdc, old_dbr);
    SelectObject(memdc, old_dpen);
    DeleteObject(dict_bg);
    DeleteObject(dict_pen);

    /* 5 dictionary control buttons (Y=38..47) */
    for (size_t i = 0; i < sizeof(g_t900_dict_bar) / sizeof(g_t900_dict_bar[0]); i++) {
        draw_board_zone_box(memdc, &g_t900_dict_bar[i], key_font ? key_font : font);
    }

    /* 37 QWERTY dictionary keys (Y=49..67) */
    HBRUSH key_br  = CreateSolidBrush(RGB(255, 255, 255));
    HPEN   key_pen = CreatePen(PS_SOLID, 1, RGB(168, 178, 194));
    SelectObject(memdc, key_font ? key_font : font);
    SetTextColor(memdc, RGB(40, 48, 62));
    for (size_t i = 0; i < sizeof(g_t900_dict_keys) / sizeof(g_t900_dict_keys[0]); i++) {
        RECT kr;
        board_rect_to_px(g_t900_dict_keys[i].x0, g_t900_dict_keys[i].y0,
                         g_t900_dict_keys[i].x1, g_t900_dict_keys[i].y1, &kr);
        HGDIOBJ ob = SelectObject(memdc, key_br);
        HGDIOBJ op = SelectObject(memdc, key_pen);
        RoundRect(memdc, kr.left + 1, kr.top + 1, kr.right - 1, kr.bottom - 1, 4, 4);
        SelectObject(memdc, ob);
        SelectObject(memdc, op);
        DrawTextW(memdc, g_t900_dict_keys[i].label, -1, &kr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    DeleteObject(key_br);
    DeleteObject(key_pen);

    /* Page borders & spine frame */
    HPEN border_pen = CreatePen(PS_SOLID, 2, RGB(120, 132, 150));
    HGDIOBJ old_pen = SelectObject(memdc, border_pen);
    HGDIOBJ old_brush = SelectObject(memdc, GetStockObject(NULL_BRUSH));
    Rectangle(memdc, BOARD_L_X0, BOARD_GRID_Y0, BOARD_L_X0 + BOARD_PAGE_GW, BOARD_GRID_Y0 + BOARD_GRID_GH);
    Rectangle(memdc, BOARD_R_X0, BOARD_GRID_Y0, BOARD_R_X0 + BOARD_PAGE_GW, BOARD_GRID_Y0 + BOARD_GRID_GH);
    MoveToEx(memdc, split_px, BOARD_GRID_Y0, NULL);
    LineTo(memdc, split_px, BOARD_GRID_Y0 + BOARD_GRID_GH);
    SelectObject(memdc, old_brush);
    SelectObject(memdc, old_pen);
    DeleteObject(border_pen);

    /* Page headers */
    SelectObject(memdc, font);
    SetTextColor(memdc, RGB(55, 68, 88));
    RECT lbl_l = {BOARD_L_X0, 8, BOARD_L_X0 + BOARD_PAGE_GW, 28};
    RECT lbl_r = {BOARD_R_X0, 8, BOARD_R_X0 + BOARD_PAGE_GW, 28};
    DrawTextW(memdc, L"T900 \u5DE6\u9875\u8BC6\u522B\u533A (X: 0~26, Y: 0~71)", -1, &lbl_l, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    DrawTextW(memdc, L"T900 \u53F3\u9875\u8BC6\u522B\u533A (X: 27~53, Y: 0~71)", -1, &lbl_r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    if (g_last_board_x >= 0 && g_last_board_y >= 0) {
        int px = 0, py = 0;
        board_xy_to_px(g_last_board_x, g_last_board_y, &px, &py);
        HPEN mark_pen = CreatePen(PS_SOLID, 2, RGB(220, 40, 40));
        old_pen = SelectObject(memdc, mark_pen);
        old_brush = SelectObject(memdc, GetStockObject(NULL_BRUSH));
        Ellipse(memdc, px - 7, py - 7, px + 8, py + 8);
        MoveToEx(memdc, px - 11, py, NULL);
        LineTo(memdc, px + 12, py);
        MoveToEx(memdc, px, py - 11, NULL);
        LineTo(memdc, px, py + 12);
        SelectObject(memdc, old_brush);
        SelectObject(memdc, old_pen);
        DeleteObject(mark_pen);
    }

    RECT status_rc = {0, BOARD_CANVAS_H, cw, ch};
    HBRUSH status_bg = CreateSolidBrush(RGB(228, 232, 238));
    FillRect(memdc, &status_rc, status_bg);
    DeleteObject(status_bg);

    wchar_t status_buf[192];
    if (g_last_board_x >= 0) {
        const wchar_t *side = (g_last_board_x < BOARD_SPLIT_X) ? L"\u5DE6\u9875" : L"\u53F3\u9875";
        const wchar_t *zname = find_t900_zone_name(g_last_board_x, g_last_board_y);
        if (zname) {
            wchar_t clean_z[48];
            size_t j = 0;
            for (size_t i = 0; zname[i] && j + 1 < sizeof(clean_z) / sizeof(clean_z[0]); i++) {
                if (zname[i] == L'\n') {
                    if (zname[i + 1] && zname[i + 1] < 0x80) clean_z[j++] = L' ';
                } else {
                    clean_z[j++] = zname[i];
                }
            }
            clean_z[j] = 0;
            swprintf(status_buf, 192,
                     L" %s | \u533A\u57DF: %s | \u5750\u6807: (X=%d, Y=%d) | 54x72 T900 \u8BC6\u522B\u533A\u6846\u67B6",
                     side, clean_z, g_last_board_x, g_last_board_y);
        } else {
            swprintf(status_buf, 192,
                     L" %s | \u70B9\u8BFB\u5750\u6807: (X=%d, Y=%d) | 54x72 T900 \u8BC6\u522B\u533A\u6846\u67B6",
                     side, g_last_board_x, g_last_board_y);
        }
    } else {
        swprintf(status_buf, 192,
                 L" \u70B9\u51FB T900 \u8BC6\u522B\u533A\u6846\u67B6\u6A21\u62DF\u70B9\u8BFB\u7B14 (\u9762\u677F\u4E0B\u53EF\u76F4\u63A5\u70B9\u89E6\u5404\u529F\u80FD\u533A | F2 \u663E\u793A/\u9690\u85CF)");
    }
    SetTextColor(memdc, RGB(35, 40, 48));
    DrawTextW(memdc, status_buf, -1, &status_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    SelectObject(memdc, old_font);
    if (small_font) DeleteObject(small_font);
    if (key_font) DeleteObject(key_font);
    BitBlt(hdc, 0, 0, cw, ch, memdc, 0, 0, SRCCOPY);
    SelectObject(memdc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(memdc);
}

static LRESULT CALLBACK BoardWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        draw_board_window(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    if (g_input_sync_ready) {
        if (msg == WM_LBUTTONDOWN) {
            int px = (int)(short)LOWORD(lp);
            int py = (int)(short)HIWORD(lp);
            if (py >= 0 && py < BOARD_CANVAS_H) {
                int bx = 0, by = 0;
                board_px_to_xy(px, py, &bx, &by);
                g_last_board_x = bx;
                g_last_board_y = by;
                enqueue_t900_board(bx, by);
                InvalidateRect(hwnd, NULL, FALSE);
                return 0;
            }
        }
        if (msg == WM_KEYDOWN && !(lp & (1 << 30))) {
            if (wp == VK_F1) { toggle_helper_window(g_keypad_hwnd); return 0; }
            if (wp == VK_F2) { toggle_helper_window(g_board_hwnd);  return 0; }
            int k = map_vk_to_t900_key(wp);
            if (k >= 0) {
                enqueue_t900_key((uint32_t)k, true, false);
                return 0;
            }
        }
        if (msg == WM_KEYUP) {
            int k = map_vk_to_t900_key(wp);
            if (k >= 0) {
                enqueue_t900_key((uint32_t)k, false, false);
                return 0;
            }
        }
    }
    if (msg == WM_CLOSE) {
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND create_board_window(HINSTANCE hInst, HWND ref_hwnd) {
    WNDCLASSW wc = {0};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = BoardWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorA(NULL, IDC_CROSS);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"BBKT900BoardWindow";
    RegisterClassW(&wc);

    RECT rrc = {0, 0, 0, 0};
    GetWindowRect(ref_hwnd, &rrc);
    RECT rc = {0, 0, BOARD_CANVAS_W, BOARD_CANVAS_H + BOARD_STATUS_H};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    int scr_w = GetSystemMetrics(SM_CXSCREEN);
    int wx = rrc.right + 10;
    if (wx + ww > scr_w) wx = (scr_w > ww) ? (scr_w - ww - 10) : 0;
    int wy = rrc.top;

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"T900 \u6A21\u62DF\u70B9\u8BFB\u677F (54x72 \u8BC6\u522B\u533A\u6846\u67B6)", style,
        wx, wy, ww, wh, NULL, NULL, hInst, NULL);
    if (!hwnd) return NULL;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return hwnd;
}

typedef struct {
    int id;
    uint32_t code;
    const wchar_t *label;
} KeypadBtnSpec;

static const KeypadBtnSpec g_op_btns[] = {
    {201, 0x06u, L"\u590D\u8BFB (Enter)"},       /* 复读 (Enter) */
    {202, 0x0Du, L"\u9762\u677F (Esc)"},         /* 面板 (Esc) */
    {203, 0x00u, L"\u97F3\u91CF+ (\u2191)"},     /* 音量+ (↑) */
    {204, 0x04u, L"\u97F3\u91CF- (\u2193)"},     /* 音量- (↓) */
    {205, 0x09u, L"\u9009\u4E66 (B)"},           /* 选书 (B) */
};

static const KeypadBtnSpec g_mod_btns[] = {
    {301, 0x05u, L"\u5B66\u4E60 (1)"},           /* 学习 (1) */
    {302, 0x0Au, L"\u542C\u8BFE\u6587 (2)"},     /* 听课文 (2) */
    {303, 0x0Bu, L"\u542C\u5199 (3)"},           /* 听写 (3) */
    {304, 0x03u, L"\u80CC\u5355\u8BCD (4)"},     /* 背单词 (4) */
    {305, 0x01u, L"\u6D4B\u9A8C (5)"},           /* 测验 (5) */
    {306, 0x0Cu, L"\u53D1\u97F3\u7EC3\u4E60 (6)"}, /* 发音练习 (6) */
    {307, 0x02u, L"\u65E9\u665A\u542C (7)"},     /* 早晚听 (7) */
    {308, 0x07u, L"\u5BB6\u957F\u52A9\u624B (8)"}, /* 家长助手 (8) */
};

#define ID_SYS_POWER_OFF  403

static LRESULT CALLBACK KeypadWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COMMAND && g_input_sync_ready && HIWORD(wp) == BN_CLICKED) {
        int id = LOWORD(wp);
        if (id == ID_SYS_POWER_OFF) {
            InterlockedExchange(&g_powering_off, 1);
            enqueue_power_off();
            if (g_main_hwnd) {
                SetWindowTextW(g_main_hwnd, L"BBK T900 Emulator - \u6B63\u5728\u5173\u673A\u4FDD\u5B58...");
                SetFocus(g_main_hwnd);
            }
            return 0;
        }
        for (size_t i = 0; i < sizeof(g_op_btns) / sizeof(g_op_btns[0]); i++) {
            if (g_op_btns[i].id == id) {
                enqueue_t900_key(g_op_btns[i].code, true, true);
                break;
            }
        }
        for (size_t i = 0; i < sizeof(g_mod_btns) / sizeof(g_mod_btns[0]); i++) {
            if (g_mod_btns[i].id == id) {
                enqueue_t900_key(g_mod_btns[i].code, true, true);
                break;
            }
        }
        if (g_main_hwnd) SetFocus(g_main_hwnd);
        return 0;
    }
    if (g_input_sync_ready && msg == WM_KEYDOWN && !(lp & (1 << 30))) {
        if (wp == VK_F1) { toggle_helper_window(g_keypad_hwnd); return 0; }
        if (wp == VK_F2) { toggle_helper_window(g_board_hwnd);  return 0; }
        int k = map_vk_to_t900_key(wp);
        if (k >= 0) {
            enqueue_t900_key((uint32_t)k, true, false);
            return 0;
        }
    }
    if (g_input_sync_ready && msg == WM_KEYUP) {
        int k = map_vk_to_t900_key(wp);
        if (k >= 0) {
            enqueue_t900_key((uint32_t)k, false, false);
            return 0;
        }
    }
    if (msg == WM_CLOSE) {
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND create_keypad_window(HINSTANCE hInst, HWND main_hwnd) {
    WNDCLASSW wc = {0};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = KeypadWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"BBKT900KeypadWindow";
    RegisterClassW(&wc);

    RECT mrc = {0, 0, 0, 0};
    GetWindowRect(main_hwnd, &mrc);
    RECT rc = {0, 0, 256, 486};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"T900 \u72EC\u7ACB\u6309\u952E", style,
        mrc.right + 10, mrc.top, rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, hInst, NULL);
    if (!hwnd) return NULL;

    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

    HWND grp_op = CreateWindowExW(
        0, L"BUTTON", L"\u5E38\u7528\u64CD\u4F5C", /* 常用操作 */
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
        10, 8, 236, 156, hwnd, NULL, hInst, NULL);
    SendMessageW(grp_op, WM_SETFONT, (WPARAM)font, TRUE);

    size_t op_cnt = sizeof(g_op_btns) / sizeof(g_op_btns[0]);
    for (size_t i = 0; i < op_cnt; i++) {
        int col = (int)(i % 2);
        int row = (int)(i / 2);
        int bx = 20 + col * 112;
        int by = 30 + row * 42;
        int bw = (i == 4) ? 216 : 104;
        HWND btn = CreateWindowExW(
            0, L"BUTTON", g_op_btns[i].label,
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx, by, bw, 34, hwnd, (HMENU)(INT_PTR)g_op_btns[i].id, hInst, NULL);
        SendMessageW(btn, WM_SETFONT, (WPARAM)font, TRUE);
    }

    HWND grp_mod = CreateWindowExW(
        0, L"BUTTON", L"\u5B66\u4E60\u4E0E\u529F\u80FD", /* 学习与功能 */
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
        10, 172, 236, 190, hwnd, NULL, hInst, NULL);
    SendMessageW(grp_mod, WM_SETFONT, (WPARAM)font, TRUE);

    size_t mod_cnt = sizeof(g_mod_btns) / sizeof(g_mod_btns[0]);
    for (size_t i = 0; i < mod_cnt; i++) {
        int col = (int)(i % 2);
        int row = (int)(i / 2);
        int bx = 20 + col * 112;
        int by = 194 + row * 40;
        HWND btn = CreateWindowExW(
            0, L"BUTTON", g_mod_btns[i].label,
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            bx, by, 104, 34, hwnd, (HMENU)(INT_PTR)g_mod_btns[i].id, hInst, NULL);
        SendMessageW(btn, WM_SETFONT, (WPARAM)font, TRUE);
    }

    HWND grp_sys = CreateWindowExW(
        0, L"BUTTON", L"\u7535\u6E90\u7BA1\u7406", /* 电源管理 */
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX,
        10, 368, 236, 74, hwnd, NULL, hInst, NULL);
    SendMessageW(grp_sys, WM_SETFONT, (WPARAM)font, TRUE);

    HWND bPwr = CreateWindowExW(
        0, L"BUTTON", L"\u5173\u673A\u4FDD\u5B58", /* 关机保存 */
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        20, 392, 216, 36, hwnd, (HMENU)(INT_PTR)ID_SYS_POWER_OFF, hInst, NULL);
    SendMessageW(bPwr, WM_SETFONT, (WPARAM)font, TRUE);

    HWND hint = CreateWindowExW(
        0, L"STATIC",
        L"\u5FEB\u6377\u952E: \u2191\u2193\u97F3\u91CF  Enter\u590D\u8BFB  F1:\u6309\u952E  F2:\u70B9\u8BFB\u677F\nEsc/M:\u9762\u677F  B:\u9009\u4E66  1-8:\u5B66\u4E60\u4E0E\u529F\u80FD\u952E",
        WS_CHILD | WS_VISIBLE | SS_CENTER,
        8, 446, 240, 36, hwnd, NULL, hInst, NULL);
    SendMessageW(hint, WM_SETFONT, (WPARAM)font, TRUE);

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return hwnd;
}

static void draw_bezel_bar(HDC hdc) {
    RECT bar = {0, 480, 640, 540};
    HBRUSH bg = CreateSolidBrush(RGB(232, 236, 242));
    FillRect(hdc, &bar, bg);
    DeleteObject(bg);

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(170, 180, 195));
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(WHITE_BRUSH));
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HGDIOBJ old_font = SelectObject(hdc, font);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(30, 40, 60));

    static const wchar_t *labels[4] = {
        L"\u9762\u677F (Esc)",
        L"\u9009\u4E66 (B)",
        L"\u590D\u8BFB (Enter)",
        L"\u5B66\u4E60 (1)"
    };
    for (int i = 0; i < 4; i++) {
        RECT r = {6 + i * 158, 486, 6 + i * 158 + 152, 534};
        RoundRect(hdc, r.left, r.top, r.right, r.bottom, 8, 8);
        DrawTextW(hdc, labels[i], -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    SelectObject(hdc, old_font);
    SelectObject(hdc, old_brush);
    SelectObject(hdc, old_pen);
    DeleteObject(pen);
}

static bool g_touch_on_lcd = false;
static int  g_last_touch_sx = -1;
static int  g_last_touch_sy = -1;

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY || msg == WM_CLOSE) {
        InterlockedExchange(&g_gui_quit, 1);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    if (msg == WM_EMU_SET_TITLE) {
        if (InterlockedCompareExchange(&g_powering_off, 0, 0) != 0) {
            return 0;
        }
        char local_title[128];
        EnterCriticalSection(&g_lcd_cs);
        memcpy(local_title, g_title_buf, sizeof(local_title));
        LeaveCriticalSection(&g_lcd_cs);
        local_title[sizeof(local_title) - 1] = 0;
        SetWindowTextA(hwnd, local_title);
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC phdc = BeginPaint(hwnd, &ps);
        EnterCriticalSection(&g_lcd_cs);
        if (g_lcd_front) {
            StretchDIBits(phdc, 0, 0, 640, 480, 0, 0, 320, 240,
                          g_lcd_front, &g_lcd_bmi, DIB_RGB_COLORS, SRCCOPY);
        }
        LeaveCriticalSection(&g_lcd_cs);
        draw_bezel_bar(phdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (g_input_sync_ready) {
        if (msg == WM_KEYDOWN && !(lp & (1 << 30))) {
            if (wp == VK_F1) { toggle_helper_window(g_keypad_hwnd); return 0; }
            if (wp == VK_F2) { toggle_helper_window(g_board_hwnd);  return 0; }
            int k = map_vk_to_t900_key(wp);
            if (k >= 0) {
                enqueue_t900_key((uint32_t)k, true, false);
                return 0;
            }
        }
        if (msg == WM_KEYUP) {
            int k = map_vk_to_t900_key(wp);
            if (k >= 0) {
                enqueue_t900_key((uint32_t)k, false, false);
                return 0;
            }
        }
        int mx = (int)(short)LOWORD(lp);
        int my = (int)(short)HIWORD(lp);
        int sx = mx / 2;
        int sy = my / 2;
        if (sx < 0) sx = 0; if (sx > 319) sx = 319;
        if (sy < 0) sy = 0;
        if (msg == WM_LBUTTONDOWN) {
            if (my >= 480 && my < 540) {
                static const uint32_t bezel_codes[4] = { 0x0Du, 0x09u, 0x06u, 0x05u };
                int idx = mx / 160;
                if (idx < 0) idx = 0;
                if (idx > 3) idx = 3;
                enqueue_t900_key(bezel_codes[idx], true, true);
                return 0;
            }
            if (my >= 0 && my < 480) {
                if (sy > 239) sy = 239;
                g_touch_on_lcd = true;
                g_last_touch_sx = sx;
                g_last_touch_sy = sy;
                SetCapture(hwnd);
                enqueue_t900_touch(true, sx, sy, true);
                return 0;
            }
        }
        if (msg == WM_MOUSEMOVE && g_touch_on_lcd && (wp & MK_LBUTTON)) {
            if (sy > 239) sy = 239;
            if (sx != g_last_touch_sx || sy != g_last_touch_sy) {
                g_last_touch_sx = sx;
                g_last_touch_sy = sy;
                enqueue_t900_touch(true, sx, sy, false);
            }
            return 0;
        }
        if (msg == WM_LBUTTONUP && g_touch_on_lcd) {
            g_touch_on_lcd = false;
            ReleaseCapture();
            if (sy > 239) sy = 239;
            enqueue_t900_touch(false, sx, sy, true);
            return 0;
        }
        if ((msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) && g_touch_on_lcd) {
            g_touch_on_lcd = false;
            enqueue_t900_touch(false,
                              (g_last_touch_sx >= 0) ? g_last_touch_sx : 0,
                              (g_last_touch_sy >= 0) ? g_last_touch_sy : 0,
                              true);
            return 0;
        }
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

enum {
    HLE_PRINTF = 1,
    HLE_UDELAY = 2,
    HLE_NF_INIT = 3,
    HLE_NF_OPEN = 4,
    HLE_NF_TOTAL = 5,
    HLE_NF_READ = 6,
    HLE_NF_WRITE = 7,
    HLE_SYSINFO_READ = 8,
    HLE_SYSINFO_WRITE = 9,
    HLE_LOAD_AVI = 10,
    HLE_LOAD_FLASH = 11,
    HLE_NF_FLUSH = 12,
    HLE_OVERLAY_GETKEY = 14,
    HLE_IDLE_WAIT = 15,
};

static void preload_bootloader_splash(Jz4740Soc *soc) {
    /* T900 bootloader renders the 320x240 RGB565 splash into 240x320 rotated
     * framebuffer 0x81F80000 before jumping to sec0_kernel.bin (0x80004000).
     * The 320x240 splash bitmap is embedded at 0x80446E10 in sec0_kernel.bin. */
    const uint32_t splash_pa = 0x00446E10u;
    const uint32_t fb_pa     = 0x01F80000u;
    const uint32_t w         = 320u;
    const uint32_t h         = 240u;
    const uint32_t total     = w * h;
    if (!soc || !soc->ram) return;
    if (splash_pa + total * 2u > JZ_RAM_SIZE || fb_pa + total * 2u > JZ_RAM_SIZE) return;

    const uint16_t *src = (const uint16_t *)(soc->ram + splash_pa);
    uint64_t nz = 0;
    for (uint32_t i = 0; i < total; i += 64u) {
        if (src[i] != 0) nz++;
    }
    if (nz < 100u) return;

    uint16_t *dst = (uint16_t *)(soc->ram + fb_pa);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t ry = h - 1u - y;
        for (uint32_t x = 0; x < w; x++) {
            dst[x * h + ry] = src[y * w + x];
        }
    }
    /* Seed initial LCDC descriptor so even early frames display the splash cleanly */
    ram_w32(soc, 0x00676A90u, 0x00676A90u);
    ram_w32(soc, 0x00676A94u, fb_pa);
    soc->lcdc_regs[0x40 / 4] = 0x00676A90u;
}

static const char *resolve_fw_path(const char *local_path, const char *dev_path) {
    FILE *f = fopen(local_path, "rb");
    if (f) { fclose(f); return local_path; }
    return dev_path;
}

static int load_overlay_bin(Jz4740Soc *soc, const char *rel_path, uint32_t load_vaddr) {
    FILE *f = fopen(rel_path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t poff = load_vaddr & 0x1FFFFFFFu;
    if (sz <= 0 || (uint64_t)poff + (uint64_t)sz > JZ_RAM_SIZE) {
        fclose(f);
        return -1;
    }
    size_t nr = fread(soc->ram + poff, 1, (size_t)sz, f);
    fclose(f);
    if (nr != (size_t)sz) return -1;
    jit_invalidate_all();
    char obuf[256];
    snprintf(obuf, sizeof(obuf), "[HLE] Loaded overlay %s (%zu bytes) -> 0x%08X\n",
             rel_path, nr, load_vaddr);
    log_utf8(obuf);
    return 0;
}

static void patch_hle_hook(uint8_t *ram, uint32_t va, uint32_t id) {
    uint32_t off = va & 0x1FFFFFFFu;
    if (off + 4 <= JZ_RAM_SIZE) {
        uint32_t op = 0xFC000000u | (id & 0xFFFFu);
        memcpy(ram + off, &op, 4);
    }
}

static void patch_all_hle_hooks(uint8_t *ram) {
    patch_hle_hook(ram, 0x800078C4u, HLE_PRINTF);
    patch_hle_hook(ram, 0x800078D8u, HLE_PRINTF);
    patch_hle_hook(ram, 0x800078ECu, HLE_PRINTF);
    patch_hle_hook(ram, 0x80004608u, HLE_UDELAY);
    patch_hle_hook(ram, 0x801A7550u, HLE_NF_INIT);
    patch_hle_hook(ram, 0x801A85C8u, HLE_NF_OPEN);
    patch_hle_hook(ram, 0x801A773Cu, HLE_NF_TOTAL);
    patch_hle_hook(ram, 0x801A77F4u, HLE_NF_READ);
    patch_hle_hook(ram, 0x801A7D20u, HLE_NF_WRITE);
    patch_hle_hook(ram, 0x801A8060u, HLE_NF_WRITE);
    patch_hle_hook(ram, 0x801A85D0u, HLE_NF_FLUSH);
    patch_hle_hook(ram, 0x801A86F4u, HLE_NF_FLUSH);
    patch_hle_hook(ram, 0x801A8D80u, HLE_NF_FLUSH);
    patch_hle_hook(ram, 0x8001DAACu, HLE_SYSINFO_READ);
    patch_hle_hook(ram, 0x8001DC50u, HLE_SYSINFO_WRITE);
    patch_hle_hook(ram, 0x800B1930u, HLE_LOAD_AVI);
    patch_hle_hook(ram, 0x800B1A38u, HLE_LOAD_FLASH);
    patch_hle_hook(ram, 0x80009770u, HLE_IDLE_WAIT);
}

static bool handle_hle(MipsCpu *cpu, uint32_t id) {
    Jz4740Soc *soc = (Jz4740Soc *)cpu->bus;
    switch (id) {
    case HLE_PRINTF:
        g_printf_calls++;
        tap_printf(cpu);
        cpu->gpr[2] = 0;
        break;
    case HLE_UDELAY: {
        g_udelay_skips++;
        uint32_t usec = cpu->gpr[4];
        if (soc->sadc_burst_rem > 0 && usec > 100u && (cpu->cp0[12][0] & 0x07u) == 0x01u) {
            cpu->gpr[4] = usec - 100u;
            uint32_t cyc = 8000u;
            cpu->cycles += (uint64_t)cyc;
            cpu->cp0[9][0] += cyc;
            jz_tick(soc, cyc);
            cpu->next_pc = cpu->pc + 4;
            cpu->in_delay_slot = false;
            return true; /* re-enter HLE_UDELAY after pending SADC burst IRQ is serviced */
        }
        if (usec == 0u) usec = 1u;
        if (usec > 1000u) usec = 1000u;
        uint32_t cyc = usec * 336u;
        cpu->cycles += (uint64_t)cyc;
        cpu->cp0[9][0] += cyc;
        jz_tick(soc, cyc);
        break;
    }
    case HLE_NF_INIT:
        ram_w32(soc, 0x0060A170u, 512u);
        ram_w32(soc, 0x0060A178u, 0u);
        ram_w32(soc, 0x007A100Cu, 0x100000u);
        ram_w32(soc, 0x007A1014u, 1024u);
        cpu->gpr[2] = 0;
        break;
    case HLE_NF_OPEN:
    case HLE_NF_FLUSH:
        cpu->gpr[2] = 0;
        break;
    case HLE_NF_TOTAL: {
        uint32_t dev = cpu->gpr[4];
        uint32_t min_secs = (dev == 0) ? 0x100000u : ((dev == 2) ? 0x10000u : 0x80000u);
        FILE *df = get_vdisk(dev);
        uint32_t secs = min_secs;
        if (df) {
            _fseeki64(df, 0, SEEK_END);
            uint64_t sz = (uint64_t)_ftelli64(df);
            uint32_t fsecs = (uint32_t)(sz / 512ULL);
            if (fsecs > secs) secs = fsecs;
        }
        cpu->gpr[2] = secs;
        break;
    }
    case HLE_NF_READ:
        cpu->gpr[2] = (uint32_t)vdisk_read(cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], soc, cpu, cpu->gpr[7]);
        break;
    case HLE_NF_WRITE:
        cpu->gpr[2] = (uint32_t)vdisk_write(cpu->gpr[4], cpu->gpr[5], cpu->gpr[6], soc, cpu, cpu->gpr[7]);
        break;
    case HLE_SYSINFO_READ:
        cpu->gpr[2] = (uint32_t)sysinfo_read(cpu, cpu->gpr[4]);
        break;
    case HLE_SYSINFO_WRITE:
        cpu->gpr[2] = (uint32_t)sysinfo_write(cpu, cpu->gpr[4]);
        break;
    case HLE_LOAD_AVI:
        overlay_key_clear();
        cpu->gpr[2] = (uint32_t)load_overlay_bin(soc, resolve_fw_path("firmware\\sec1_mplayer.bin", "..\\unpacked\\t900os\\sec1_mplayer.bin"), 0x81C00020u);
        break;
    case HLE_LOAD_FLASH:
        overlay_key_clear();
        cpu->gpr[2] = (uint32_t)load_overlay_bin(soc, resolve_fw_path("firmware\\sec2_engine.bin", "..\\unpacked\\t900os\\sec2_engine.bin"), 0x81C00020u);
        break;
    case HLE_OVERLAY_GETKEY: {
        uint32_t ok = 0;
        if (overlay_key_pop(&ok)) {
            if (cpu->gpr[4]) cpu->write32(cpu->bus, cpu->gpr[4], ok);
            cpu->gpr[2] = ok;
        } else {
            cpu->gpr[2] = 0;
        }
        break;
    }
    case HLE_IDLE_WAIT:
        if ((cpu->cp0[12][0] & 0x07u) == 0x01u &&
            jz_get_ip_lines(soc) == 0u &&
            (cpu->cp0[13][0] & cpu->cp0[12][0] & 0xFF00u) == 0u) {
            cpu->wait_idle = true;
        }
        break;
    default:
        return false;
    }
    cpu->pc = cpu->gpr[31];
    cpu->next_pc = cpu->pc + 4;
    cpu->in_delay_slot = false;
    return true;
}

typedef struct {
    MipsCpu   *cpu;
    Jz4740Soc *soc;
    HWND       main_hwnd;
} EmuThreadCtx;

static DWORD WINAPI emu_thread_proc(LPVOID param) {
    EmuThreadCtx *ctx = (EmuThreadCtx *)param;
    MipsCpu *cpu = ctx->cpu;
    Jz4740Soc *soc = ctx->soc;

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    uint32_t *back_bgra = (uint32_t *)calloc(320u * 240u, 4u);

    LARGE_INTEGER qpf, qpc_start, qpc_now, qpc_prev, qpc_render, qpc_stat, qpc_autosave;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qpc_stat);
    qpc_prev = qpc_stat;
    qpc_render = qpc_stat;
    qpc_autosave = qpc_stat;
    uint64_t stat_cycles = cpu->cycles;
    uint32_t frames = 0;
    const double target_hz = 336000000.0; /* Real JZ4740 336 MHz clock */
    double cyc_budget = target_hz * 0.016;

    while (InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0 && !cpu->halted) {
        drain_input_events(soc);

        QueryPerformanceCounter(&qpc_start);
        {
            double dt = (double)(qpc_start.QuadPart - qpc_prev.QuadPart) / (double)qpf.QuadPart;
            qpc_prev = qpc_start;
            if (dt > 0.05) dt = 0.05;
            cyc_budget += dt * target_hz;
            if (cyc_budget > target_hz * 0.032) cyc_budget = target_hz * 0.032;
        }
        double frame_budget = (double)qpf.QuadPart * 0.016;
        while (cyc_budget > 0.0 && !cpu->halted && InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0) {
            int batch = (soc->touch_down || soc->sadc_q_r != soc->sadc_q_w) ? 512 : 2048;
            for (uint32_t i = 0; i < 64u && cyc_budget > 0.0 && !cpu->halted; i++) {
                if ((i & 7u) == 0u && g_input_q_r != g_input_q_w) {
                    drain_input_events(soc);
                }
                uint64_t cyc_before = cpu->cycles;
                int ran = jit_run_batch(cpu, batch);
                if (ran > 0) {
                    cyc_budget -= (double)(cpu->cycles - cyc_before);
                    jz_tick(soc, (uint32_t)ran);
                    mips_check_interrupt(cpu, jz_get_ip_lines(soc));
                } else {
                    break;
                }
            }
            QueryPerformanceCounter(&qpc_now);
            if ((double)(qpc_now.QuadPart - qpc_start.QuadPart) >= frame_budget) break;
        }

        QueryPerformanceCounter(&qpc_now);
        if (back_bgra && (double)(qpc_now.QuadPart - qpc_render.QuadPart) >= frame_budget) {
            uint32_t w = 320, h = 240;
            if (jz_render_fb_bgra(soc, back_bgra, &w, &h, NULL)) {
                EnterCriticalSection(&g_lcd_cs);
                if (g_lcd_front) {
                    memcpy(g_lcd_front, back_bgra, 320u * 240u * 4u);
                }
                LeaveCriticalSection(&g_lcd_cs);
                RECT lcd_rc = {0, 0, 640, 480};
                InvalidateRect(ctx->main_hwnd, &lcd_rc, FALSE);
            }
            qpc_render = qpc_now;
            frames++;
        }

        double sec = (double)(qpc_now.QuadPart - qpc_stat.QuadPart) / (double)qpf.QuadPart;
        if ((double)(qpc_now.QuadPart - qpc_autosave.QuadPart) / (double)qpf.QuadPart >= 0.25) {
            autosave_sysinfo_if_dirty(soc, "live");
            qpc_autosave = qpc_now;
        }
        if (sec >= 1.0) {
            double mips = (double)(cpu->cycles - stat_cycles) / (sec * 1e6);
            EnterCriticalSection(&g_lcd_cs);
            snprintf(g_title_buf, sizeof(g_title_buf),
                     "BBK T900 Emulator (320x240) - %.1f MIPS | %u FPS",
                     mips, (unsigned)(frames / sec + 0.5));
            LeaveCriticalSection(&g_lcd_cs);
            PostMessageA(ctx->main_hwnd, WM_EMU_SET_TITLE, 0, 0);
            qpc_stat = qpc_now;
            stat_cycles = cpu->cycles;
            frames = 0;
            flush_logs();
        }

        if (cyc_budget <= 0.0 && InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0 && !cpu->halted) {
            Sleep(1);
        }
    }

    if (cpu->halted && InterlockedCompareExchange(&g_gui_quit, 0, 0) == 0) {
        PostMessageA(ctx->main_hwnd, WM_CLOSE, 0, 0);
    }

    free(back_bgra);
    if (SUCCEEDED(co_hr)) CoUninitialize();
    return 0;
}

int main(int argc, char **argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, NULL, _IOFBF, 4096);
    {
        char exe_dir[MAX_PATH];
        DWORD len = GetModuleFileNameA(NULL, exe_dir, sizeof(exe_dir));
        if (len > 0 && len < sizeof(exe_dir)) {
            char *slash = strrchr(exe_dir, '\\');
            if (slash) { *slash = 0; SetCurrentDirectoryA(exe_dir); }
        }
    }
    const char *fw_path = resolve_fw_path("firmware\\sec0_kernel.bin", "..\\unpacked\\t900os\\sec0_kernel.bin");
    const char *fb_path = "fb.bmp";
    uint64_t max_steps = 20000000ULL;
    bool verbose_mmio = false;
    bool gui_mode = true;
    bool auto_cal = false;
    int  auto_cal_stage = 0;
    bool test_mic = false;
    int inject_key = -1;
    bool inject_key_done = false;
    bool has_inject_touch = false;
    int inject_tx = 0, inject_ty = 0;
    int inject_touch_stage = 0;
    bool has_inject_touch2 = false;
    int inject_tx2 = 0, inject_ty2 = 0;
    int inject_touch2_stage = 0;
    bool has_inject_touch3 = false;
    int inject_tx3 = 0, inject_ty3 = 0;
    int inject_touch3_stage = 0;
    bool has_inject_touch4 = false;
    int inject_tx4 = 0, inject_ty4 = 0;
    int inject_touch4_stage = 0;
    int inject_key2 = -1;
    bool inject_key2_done = false;
    bool inject_power = false;
    bool inject_power_done = false;
    bool has_inject_board = false;
    int inject_bx = 0, inject_by = 0;
    bool inject_board_done = false;
    bool has_inject_stroke = false;
    int stroke_x0 = 0, stroke_y0 = 0, stroke_x1 = 0, stroke_y1 = 0;
    uint64_t stroke_start_cycles = 900000000ULL;
    int stroke_step = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            max_steps = strtoull(argv[++i], NULL, 0);
            gui_mode = false;
        } else if (strcmp(argv[i], "-headless") == 0) {
            gui_mode = false;
        } else if (strcmp(argv[i], "-dump-fb") == 0 && i + 1 < argc) {
            fb_path = argv[++i];
        } else if (strcmp(argv[i], "-inject-key") == 0 && i + 1 < argc) {
            inject_key = (int)strtol(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-inject-touch") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx, &inject_ty) == 2) {
                has_inject_touch = true;
            }
        } else if (strcmp(argv[i], "-inject-touch2") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx2, &inject_ty2) == 2) {
                has_inject_touch2 = true;
            }
        } else if (strcmp(argv[i], "-inject-touch3") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx3, &inject_ty3) == 2) {
                has_inject_touch3 = true;
            }
        } else if (strcmp(argv[i], "-inject-touch4") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_tx4, &inject_ty4) == 2) {
                has_inject_touch4 = true;
            }
        } else if (strcmp(argv[i], "-inject-key2") == 0 && i + 1 < argc) {
            inject_key2 = (int)strtol(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "-inject-power") == 0) {
            inject_power = true;
        } else if (strcmp(argv[i], "-inject-board") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &inject_bx, &inject_by) == 2) {
                has_inject_board = true;
            }
        } else if (strcmp(argv[i], "-inject-stroke") == 0 && i + 1 < argc) {
            unsigned long long sm = 900ULL;
            int cnt = sscanf(argv[++i], "%d,%d,%d,%d,%llu", &stroke_x0, &stroke_y0, &stroke_x1, &stroke_y1, &sm);
            if (cnt >= 4) {
                has_inject_stroke = true;
                stroke_start_cycles = sm * 1000000ULL;
            }
        } else if (strcmp(argv[i], "-v") == 0) {
            verbose_mmio = true;
        } else if (strcmp(argv[i], "-gui") == 0) {
            gui_mode = true;
        } else if (strcmp(argv[i], "-auto-cal") == 0) {
            auto_cal = true;
            gui_mode = false;
        } else if (strcmp(argv[i], "-test-mic") == 0) {
            test_mic = true;
            gui_mode = false;
        } else {
            fw_path = argv[i];
        }
    }

    FILE *f = fopen(fw_path, "rb");
    if (!f) { fprintf(stderr, "Failed to open firmware: %s\n", fw_path); return 1; }
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize <= 0 || LOAD_POFF + (uint64_t)fsize > JZ_RAM_SIZE) {
        fprintf(stderr, "Invalid firmware size: %ld\n", fsize);
        fclose(f);
        return 1;
    }

    MipsCpu cpu;
    Jz4740Soc soc;
    if (!jz_init(&soc, &cpu, NULL, verbose_mmio)) {
        fprintf(stderr, "Failed to init JZ4740 SoC\n");
        fclose(f);
        return 1;
    }

    size_t nread = fread(soc.ram + LOAD_POFF, 1, (size_t)fsize, f);
    fclose(f);
    fprintf(stderr, "Loaded %zu bytes from %s at 0x%08X\n", nread, fw_path, LOAD_VADDR);

    mips_init(&cpu, LOAD_VADDR);
    cpu.ram      = soc.ram;
    cpu.ram_size = JZ_RAM_SIZE;
    cpu.bus      = &soc;
    cpu.hle_fn   = handle_hle;
    cpu.read8   = jz_read8;
    cpu.read16  = jz_read16;
    cpu.read32  = jz_read32;
    cpu.write8  = jz_write8;
    cpu.write16 = jz_write16;
    cpu.write32 = jz_write32;
    patch_all_hle_hooks(soc.ram);
    preload_bootloader_splash(&soc);

    init_logs();
    jit_init();
    soc.log_fn = log_utf8;
    soc.audio_enabled = gui_mode;
    {
        char hbuf[256];
        snprintf(hbuf, sizeof(hbuf), "[EMU] Loaded %zu bytes from %s at 0x%08X (gui=%d)\n",
                 nread, fw_path, LOAD_VADDR, gui_mode ? 1 : 0);
        log_utf8(hbuf);
    }

    if (test_mic) {
        HRESULT co_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        soc.log_fn = log_utf8;
        int rc = jz_mic_self_test(&soc, 22050, 500);
        close_logs();
        for (int d = 0; d < 4; d++) {
            if (g_disks[d]) fclose(g_disks[d]);
        }
        jit_destroy();
        jz_destroy(&soc);
        if (SUCCEEDED(co_hr)) CoUninitialize();
        return rc;
    }

    bool com_inited = false;
    if (gui_mode) {
        com_inited = SUCCEEDED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED));
        timeBeginPeriod(1);
        InitializeCriticalSection(&g_lcd_cs);
        InitializeCriticalSection(&g_input_cs);
        g_input_sync_ready = true;

        g_lcd_front = (uint32_t *)calloc(320u * 240u, 4u);
        BITMAPINFO bmi = {0};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = 320;
        bmi.bmiHeader.biHeight = -240;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        g_lcd_bmi = bmi;
        if (g_lcd_front) {
            uint32_t w0 = 320, h0 = 240;
            uint64_t nz0 = 0;
            jz_render_fb_bgra(&soc, g_lcd_front, &w0, &h0, &nz0);
        }

        HINSTANCE hInst = GetModuleHandleA(NULL);
        WNDCLASSA wc = {0};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = "BBKT900Emu";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassA(&wc);

        RECT rc = {0, 0, 640, 540};
        DWORD main_style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        AdjustWindowRect(&rc, main_style, FALSE);
        HWND hwnd = CreateWindowExA(0, "BBKT900Emu", "BBK T900 Emulator (320x240)",
                                    main_style | WS_VISIBLE,
                                    CW_USEDEFAULT, CW_USEDEFAULT,
                                    rc.right - rc.left, rc.bottom - rc.top,
                                    NULL, NULL, hInst, NULL);
        g_main_hwnd = hwnd;
        g_keypad_hwnd = create_keypad_window(hInst, hwnd);
        g_board_hwnd = create_board_window(hInst, g_keypad_hwnd ? g_keypad_hwnd : hwnd);
        if (hwnd) SetFocus(hwnd);
        jz_mic_request_permission(&soc);

        EmuThreadCtx emu_ctx = { &cpu, &soc, hwnd };
        HANDLE emu_th = hwnd ? CreateThread(NULL, 0, emu_thread_proc, &emu_ctx, 0, NULL) : NULL;
        if (emu_th) {
            MSG msg;
            while (GetMessageA(&msg, NULL, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
            InterlockedExchange(&g_gui_quit, 1);
            WaitForSingleObject(emu_th, INFINITE);
            CloseHandle(emu_th);
        } else {
            InterlockedExchange(&g_gui_quit, 1);
        }

        if (g_board_hwnd)  { DestroyWindow(g_board_hwnd);  g_board_hwnd = NULL; }
        if (g_keypad_hwnd) { DestroyWindow(g_keypad_hwnd); g_keypad_hwnd = NULL; }
        g_main_hwnd = NULL;

        if (!cpu.halted) {
            autosave_sysinfo_if_dirty(&soc, "exit");
        }

        EnterCriticalSection(&g_lcd_cs);
        free(g_lcd_front);
        g_lcd_front = NULL;
        LeaveCriticalSection(&g_lcd_cs);

        g_input_sync_ready = false;
        DeleteCriticalSection(&g_lcd_cs);
        DeleteCriticalSection(&g_input_cs);
        timeEndPeriod(1);
    } else {
        uint64_t next_autosave_cyc = 80000000ULL;
        while (cpu.cycles < max_steps && !cpu.halted) {
            if (inject_key >= 0 && !inject_key_done && cpu.cycles >= 500000000ULL) {
                inject_key_done = true;
                inject_t900_key(&soc, (uint32_t)inject_key, true, true);
            }
            if (inject_power && !inject_power_done && cpu.cycles >= 700000000ULL) {
                inject_power_done = true;
                log_utf8("[POWER] AUTO-INJECT power-off (holding PB31 LOW)\n");
                jz_press_power_key(&soc, 800000000u);
            }
            if (has_inject_board && !inject_board_done && cpu.cycles >= 750000000ULL) {
                inject_board_done = true;
                inject_t900_board(&soc, inject_bx, inject_by);
            }
            if (has_inject_touch) {
                if (inject_touch_stage == 0 && cpu.cycles >= 620000000ULL) {
                    inject_touch_stage = 1;
                    inject_t900_touch(&soc, true, inject_tx, inject_ty);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH] AUTO-INJECT DOWN (%d,%d)\n", inject_tx, inject_ty);
                    log_utf8(tbuf);
                } else if (inject_touch_stage == 1 && cpu.cycles >= 630000000ULL) {
                    inject_touch_stage = 2;
                    inject_t900_touch(&soc, false, inject_tx, inject_ty);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH] AUTO-INJECT UP (%d,%d)\n", inject_tx, inject_ty);
                    log_utf8(tbuf);
                }
            }
            if (has_inject_touch2) {
                if (inject_touch2_stage == 0 && cpu.cycles >= 720000000ULL) {
                    inject_touch2_stage = 1;
                    inject_t900_touch(&soc, true, inject_tx2, inject_ty2);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH2] AUTO-INJECT DOWN (%d,%d)\n", inject_tx2, inject_ty2);
                    log_utf8(tbuf);
                } else if (inject_touch2_stage == 1 && cpu.cycles >= 730000000ULL) {
                    inject_touch2_stage = 2;
                    inject_t900_touch(&soc, false, inject_tx2, inject_ty2);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH2] AUTO-INJECT UP (%d,%d)\n", inject_tx2, inject_ty2);
                    log_utf8(tbuf);
                }
            }
            if (has_inject_touch3) {
                if (inject_touch3_stage == 0 && cpu.cycles >= 820000000ULL) {
                    inject_touch3_stage = 1;
                    inject_t900_touch(&soc, true, inject_tx3, inject_ty3);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH3] AUTO-INJECT DOWN (%d,%d)\n", inject_tx3, inject_ty3);
                    log_utf8(tbuf);
                } else if (inject_touch3_stage == 1 && cpu.cycles >= 830000000ULL) {
                    inject_touch3_stage = 2;
                    inject_t900_touch(&soc, false, inject_tx3, inject_ty3);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH3] AUTO-INJECT UP (%d,%d)\n", inject_tx3, inject_ty3);
                    log_utf8(tbuf);
                }
            }
            if (has_inject_touch4) {
                if (inject_touch4_stage == 0 && cpu.cycles >= 1150000000ULL) {
                    inject_touch4_stage = 1;
                    inject_t900_touch(&soc, true, inject_tx4, inject_ty4);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH4] AUTO-INJECT DOWN (%d,%d)\n", inject_tx4, inject_ty4);
                    log_utf8(tbuf);
                } else if (inject_touch4_stage == 1 && cpu.cycles >= 1160000000ULL) {
                    inject_touch4_stage = 2;
                    inject_t900_touch(&soc, false, inject_tx4, inject_ty4);
                    char tbuf[96];
                    snprintf(tbuf, sizeof(tbuf), "[TOUCH4] AUTO-INJECT UP (%d,%d)\n", inject_tx4, inject_ty4);
                    log_utf8(tbuf);
                }
            }
            if (inject_key2 >= 0 && !inject_key2_done && cpu.cycles >= 1050000000ULL) {
                inject_key2_done = true;
                inject_t900_key(&soc, (uint32_t)inject_key2, true, true);
            }
            if (has_inject_stroke && stroke_step <= 16) {
                uint64_t t_step = stroke_start_cycles + (uint64_t)stroke_step * 500000ULL;
                if (cpu.cycles >= t_step) {
                    if (stroke_step < 16) {
                        int sx = stroke_x0 + (stroke_x1 - stroke_x0) * stroke_step / 15;
                        int sy = stroke_y0 + (stroke_y1 - stroke_y0) * stroke_step / 15;
                        inject_t900_touch(&soc, true, sx, sy);
                        if (stroke_step == 0) {
                            char sbuf[96];
                            snprintf(sbuf, sizeof(sbuf), "[STROKE] START (%d,%d)->(%d,%d)\n",
                                     stroke_x0, stroke_y0, stroke_x1, stroke_y1);
                            log_utf8(sbuf);
                        }
                    } else {
                        inject_t900_touch(&soc, false, stroke_x1, stroke_y1);
                        log_utf8("[STROKE] PEN UP\n");
                    }
                    stroke_step++;
                }
            }
            if (auto_cal && auto_cal_stage < 8) {
                static const int pts[4][2] = {{10, 10}, {310, 10}, {310, 230}, {10, 230}};
                int p = auto_cal_stage / 2;
                bool is_up = (auto_cal_stage & 1) != 0;
                uint64_t t_ev = 150000000ULL + (uint64_t)p * 40000000ULL + (is_up ? 10000000ULL : 0ULL);
                if (cpu.cycles >= t_ev) {
                    jz_set_touch(&soc, !is_up, pts[p][0], pts[p][1]);
                    char tbuf[128];
                    snprintf(tbuf, sizeof(tbuf),
                             is_up ? "[TOUCH] AUTO UP screen=(%d,%d)\n" : "\n[TOUCH] AUTO DOWN screen=(%d,%d)\n",
                             pts[p][0], pts[p][1]);
                    log_utf8(tbuf);
                    auto_cal_stage++;
                }
            }
            int ran = jit_run_batch(&cpu, 1024);
            if (ran > 0) {
                jz_tick(&soc, (uint32_t)ran);
                mips_check_interrupt(&cpu, jz_get_ip_lines(&soc));
            }
            if (cpu.cycles >= next_autosave_cyc) {
                autosave_sysinfo_if_dirty(&soc, "live");
                next_autosave_cyc = cpu.cycles + 80000000ULL;
            }
        }
    }

    {
        char fbuf[512];
        snprintf(fbuf, sizeof(fbuf),
                 "\n[EMU] Exit @ %llu cycles (PC=0x%08X, printf=%llu, audio_chunks=%llu, mic_chunks=%llu, dev0 R=%llu W=%llu, dev3 R=%llu W=%llu)\n",
                 (unsigned long long)cpu.cycles, cpu.pc, (unsigned long long)g_printf_calls,
                 (unsigned long long)soc.audio_chunks,
                 (unsigned long long)soc.mic_chunks,
                 (unsigned long long)g_nf_reads[0], (unsigned long long)g_nf_writes[0],
                 (unsigned long long)g_nf_reads[3], (unsigned long long)g_nf_writes[3]);
        log_utf8(fbuf);
    }
    close_logs();
    for (int d = 0; d < 4; d++) {
        if (g_disks[d]) fclose(g_disks[d]);
    }

    fprintf(stderr, "\n=== CPU State @ %llu cycles (halted=%d, wait=%d, udelay_skips=%llu, printf_calls=%llu, audio_chunks=%llu, mic_chunks=%llu) ===\n",
            (unsigned long long)cpu.cycles, cpu.halted, cpu.wait_idle,
            (unsigned long long)g_udelay_skips, (unsigned long long)g_printf_calls,
            (unsigned long long)soc.audio_chunks, (unsigned long long)soc.mic_chunks);
    fprintf(stderr, "Disk I/O: dev0(A:) R=%llu W=%llu | dev1(res) R=%llu W=%llu | dev2(hide) R=%llu W=%llu | dev3 R=%llu W=%llu\n",
            (unsigned long long)g_nf_reads[0], (unsigned long long)g_nf_writes[0],
            (unsigned long long)g_nf_reads[1], (unsigned long long)g_nf_writes[1],
            (unsigned long long)g_nf_reads[2], (unsigned long long)g_nf_writes[2],
            (unsigned long long)g_nf_reads[3], (unsigned long long)g_nf_writes[3]);
    fprintf(stderr, "PC=0x%08X RA=0x%08X SP=0x%08X GP=0x%08X\n",
            cpu.pc, cpu.gpr[31], cpu.gpr[29], cpu.gpr[28]);
    fprintf(stderr, "Status=0x%08X Cause=0x%08X EPC=0x%08X\n",
            cpu.cp0[12][0], cpu.cp0[13][0], cpu.cp0[14][0]);

    jz_print_summary(&soc);
    if (fb_path) jz_dump_fb_bmp(&soc, fb_path);
    jit_destroy();
    jz_destroy(&soc);
    if (com_inited) CoUninitialize();
    return 0;
}
