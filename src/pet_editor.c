#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>

/* T900 sysinfo.bin (2048 bytes, g_sysinfoAdmin at RAM 0x80A712A0)
 * osinfo.PetInfo (136 bytes, mirrored to g_Petuseinfo at 0x806959A0) is at offset 0x3F8:
 *   +0x00 (0x3F8): uint32_t Age            (宠物年龄)
 *   +0x04 (0x3FC): uint32_t Petupgradetime (升级累计时间)
 *   +0x08 (0x400): uint32_t Moon           (月亮数, 0..999)
 *   +0x0C (0x404): uint32_t Star           (星星数, 0..999)
 *   +0x10 (0x408): uint8_t  isAllClear     (0 or 1: 隐藏下一关需求)
 *   +0x11 (0x409): uint8_t  CurStory       (当前故事序号, 默认 0)
 *   +0x12 (0x40A): uint8_t  TotalStages    (当前故事总关数, 喜羊羊勇斗怪兽固定为 8)
 *   +0x13 (0x40B): uint8_t  PassedCount    (0..8: 已通关关数)
 */
#define SYSINFO_SIZE        2048
#define OFF_PET_BASE        0x3F8
#define OFF_PET_AGE         (OFF_PET_BASE + 0x00)
#define OFF_PET_MOON        (OFF_PET_BASE + 0x08)
#define OFF_PET_STAR        (OFF_PET_BASE + 0x0C)
#define OFF_PET_ALL_CLEAR   (OFF_PET_BASE + 0x10)
#define OFF_PET_CUR_STORY   (OFF_PET_BASE + 0x11)
#define OFF_PET_TOTAL_STAGE (OFF_PET_BASE + 0x12)
#define OFF_PET_PASSED      (OFF_PET_BASE + 0x13)

#define ID_EDIT_PATH    101
#define ID_BTN_BROWSE   102
#define ID_EDIT_MOON    103
#define ID_EDIT_STAR    104
#define ID_EDIT_AGE     105
#define ID_COMBO_PASSED 106
#define ID_COMBO_STORY  107
#define ID_CHK_CLEAR    108
#define ID_BTN_RESET    109
#define ID_BTN_LV5      110
#define ID_BTN_ALL      111
#define ID_BTN_MAX      112
#define ID_BTN_RELOAD   113
#define ID_BTN_SAVE     114
#define ID_LBL_STATUS   115

typedef struct {
    uint32_t moon;
    uint32_t star;
    uint32_t age;
    uint8_t  passed;
    uint8_t  story;
    uint8_t  all_clear;
} T900PetValues;

static HWND g_hPath   = NULL;
static HWND g_hMoon   = NULL;
static HWND g_hStar   = NULL;
static HWND g_hAge    = NULL;
static HWND g_hPassed = NULL;
static HWND g_hStory  = NULL;
static HWND g_hClear  = NULL;
static HWND g_hStatus = NULL;
static wchar_t g_file_path[MAX_PATH] = {0};

static uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void clamp_pet_values(T900PetValues *v) {
    if (v->moon > 999u) v->moon = 999u;
    if (v->star > 999u) v->star = 999u;
    if (v->age > 999u) v->age = 999u;
    if (v->passed > 8u) v->passed = 8u;
    if (v->story > 3u) v->story = 0u;
    v->all_clear = v->all_clear ? 1u : 0u;
}

static void set_status(const wchar_t *msg) {
    if (g_hStatus) SetWindowTextW(g_hStatus, msg);
}

static bool read_pet_from_file(const wchar_t *path, T900PetValues *out, wchar_t *err, size_t err_cap) {
    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        if (err) _snwprintf(err, err_cap, L"无法打开文件：%s\n请确认 sysinfo.bin 已存在（至少运行一次模拟器后生成）。", path);
        return false;
    }
    uint8_t buf[SYSINFO_SIZE];
    size_t n = fread(buf, 1, SYSINFO_SIZE, f);
    fclose(f);
    if (n != SYSINFO_SIZE) {
        if (err) _snwprintf(err, err_cap, L"文件大小不正确（实际 %zu 字节，应为 2048 字节）。", n);
        return false;
    }
    T900PetValues v;
    v.age       = rd32_le(buf + OFF_PET_AGE);
    v.moon      = rd32_le(buf + OFF_PET_MOON);
    v.star      = rd32_le(buf + OFF_PET_STAR);
    v.all_clear = buf[OFF_PET_ALL_CLEAR] ? 1u : 0u;
    v.story     = buf[OFF_PET_CUR_STORY];
    v.passed    = buf[OFF_PET_PASSED];
    clamp_pet_values(&v);
    *out = v;
    return true;
}

static bool write_pet_to_file(const wchar_t *path, const T900PetValues *in_val, wchar_t *err, size_t err_cap) {
    T900PetValues v = *in_val;
    clamp_pet_values(&v);

    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        if (err) _snwprintf(err, err_cap, L"无法读取文件：%s", path);
        return false;
    }
    uint8_t buf[SYSINFO_SIZE];
    size_t n = fread(buf, 1, SYSINFO_SIZE, f);
    fclose(f);
    if (n != SYSINFO_SIZE) {
        if (err) _snwprintf(err, err_cap, L"文件大小不正确（实际 %zu 字节，应为 2048 字节）。", n);
        return false;
    }

    /* Create one-time backup sysinfo.bin.bak if not already present */
    wchar_t bak_path[MAX_PATH + 8];
    _snwprintf(bak_path, MAX_PATH + 8, L"%s.bak", path);
    FILE *fbak_chk = _wfopen(bak_path, L"rb");
    if (fbak_chk) {
        fclose(fbak_chk);
    } else {
        FILE *fbak = _wfopen(bak_path, L"wb");
        if (fbak) {
            fwrite(buf, 1, SYSINFO_SIZE, fbak);
            fclose(fbak);
        }
    }

    wr32_le(buf + OFF_PET_AGE,  v.age);
    wr32_le(buf + OFF_PET_MOON, v.moon);
    wr32_le(buf + OFF_PET_STAR, v.star);
    buf[OFF_PET_ALL_CLEAR]   = v.all_clear;
    buf[OFF_PET_CUR_STORY]   = v.story;
    buf[OFF_PET_TOTAL_STAGE] = 8u; /* 智勇大闯关之喜羊羊勇斗怪兽共 8 个可玩关卡 */
    buf[OFF_PET_PASSED]      = v.passed;

    bool wrote = false;
    wchar_t tmp_path[MAX_PATH + 8];
    _snwprintf(tmp_path, MAX_PATH + 8, L"%s.tmp", path);
    FILE *ftmp = _wfopen(tmp_path, L"wb");
    if (ftmp) {
        size_t nw = fwrite(buf, 1, SYSINFO_SIZE, ftmp);
        fclose(ftmp);
        if (nw == SYSINFO_SIZE && MoveFileExW(tmp_path, path, MOVEFILE_REPLACE_EXISTING)) {
            wrote = true;
        } else {
            DeleteFileW(tmp_path);
        }
    }
    if (!wrote) {
        FILE *fw = _wfopen(path, L"wb");
        if (!fw) {
            if (err) _snwprintf(err, err_cap, L"无法写入文件：%s\n请检查文件是否被占用或只读。", path);
            return false;
        }
        size_t nw = fwrite(buf, 1, SYSINFO_SIZE, fw);
        fclose(fw);
        if (nw != SYSINFO_SIZE) {
            if (err) _snwprintf(err, err_cap, L"写入不完整（写入 %zu / 2048 字节）。", nw);
            return false;
        }
    }
    return true;
}

static void apply_values_to_ui(const T900PetValues *v) {
    wchar_t num[32];
    _snwprintf(num, 32, L"%u", v->moon);
    SetWindowTextW(g_hMoon, num);
    _snwprintf(num, 32, L"%u", v->star);
    SetWindowTextW(g_hStar, num);
    _snwprintf(num, 32, L"%u", v->age);
    SetWindowTextW(g_hAge, num);
    SendMessageW(g_hPassed, CB_SETCURSEL, (WPARAM)v->passed, 0);
    SendMessageW(g_hStory, CB_SETCURSEL, (WPARAM)v->story, 0);
    SendMessageW(g_hClear, BM_SETCHECK, v->all_clear ? BST_CHECKED : BST_UNCHECKED, 0);
}

static uint32_t read_edit_u32(HWND hEdit, uint32_t max_val) {
    wchar_t buf[32] = {0};
    GetWindowTextW(hEdit, buf, 32);
    unsigned long val = wcstoul(buf, NULL, 10);
    if (val > max_val) val = max_val;
    return (uint32_t)val;
}

static void load_into_ui(HWND hwnd, bool show_error_box) {
    GetWindowTextW(g_hPath, g_file_path, MAX_PATH);
    T900PetValues v = {0};
    wchar_t err[512] = {0};
    if (!read_pet_from_file(g_file_path, &v, err, 512)) {
        set_status(L"未加载：请点击“浏览...”选择有效的 sysinfo.bin");
        if (show_error_box) MessageBoxW(hwnd, err, L"读取失败", MB_OK | MB_ICONWARNING);
        return;
    }
    apply_values_to_ui(&v);

    wchar_t st[160];
    _snwprintf(st, 160, L"已读取：月亮 %u | 星星 %u | 年龄 %u | 通关 %u/8",
               v.moon, v.star, v.age, v.passed);
    set_status(st);
}

static void save_from_ui(HWND hwnd) {
    GetWindowTextW(g_hPath, g_file_path, MAX_PATH);
    T900PetValues v;
    v.moon      = read_edit_u32(g_hMoon, 999u);
    v.star      = read_edit_u32(g_hStar, 999u);
    v.age       = read_edit_u32(g_hAge, 999u);
    int p_sel   = (int)SendMessageW(g_hPassed, CB_GETCURSEL, 0, 0);
    int s_sel   = (int)SendMessageW(g_hStory, CB_GETCURSEL, 0, 0);
    v.passed    = (uint8_t)((p_sel >= 0 && p_sel <= 8) ? p_sel : 0);
    v.story     = (uint8_t)((s_sel >= 0 && s_sel <= 3) ? s_sel : 0);
    v.all_clear = (SendMessageW(g_hClear, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1u : 0u;
    apply_values_to_ui(&v);

    wchar_t err[512] = {0};
    if (!write_pet_to_file(g_file_path, &v, err, 512)) {
        MessageBoxW(hwnd, err, L"保存失败", MB_OK | MB_ICONERROR);
        return;
    }
    wchar_t st[160];
    _snwprintf(st, 160, L"保存成功：月亮 %u | 星星 %u | 年龄 %u（模拟器运行中会自动热同步）",
               v.moon, v.star, v.age);
    set_status(st);

    wchar_t msg[360];
    _snwprintf(msg, 360,
        L"T900 宠物存档已成功修改！\n\n"
        L"• 月亮数：%u\n"
        L"• 星星数：%u\n"
        L"• 宠物年龄：%u\n"
        L"• 已通关数：%u / 8（故事序号 %u）\n"
        L"• 全部通关标志：%s\n\n"
        L"提示：若模拟器正在运行，约 0.25 秒内会自动热同步到内存（重新进入宠物/闯关界面即可刷新显示）；若未运行，下次启动时生效。",
        v.moon, v.star, v.age, v.passed, v.story, v.all_clear ? L"开启" : L"关闭");
    MessageBoxW(hwnd, msg, L"修改成功", MB_OK | MB_ICONINFORMATION);
}

static void browse_file(HWND hwnd) {
    wchar_t buf[MAX_PATH] = {0};
    GetWindowTextW(g_hPath, buf, MAX_PATH);
    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = L"T900 存档文件 (sysinfo.bin)\0sysinfo.bin;*.bin\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile   = buf;
    ofn.nMaxFile    = MAX_PATH;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    ofn.lpstrTitle  = L"选择 T900 模拟器存档 (sysinfo.bin)";
    if (GetOpenFileNameW(&ofn)) {
        SetWindowTextW(g_hPath, buf);
        load_into_ui(hwnd, true);
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == ID_BTN_BROWSE) {
            browse_file(hwnd);
        } else if (id == ID_BTN_RELOAD) {
            load_into_ui(hwnd, true);
        } else if (id == ID_BTN_SAVE) {
            save_from_ui(hwnd);
        } else if (id == ID_BTN_RESET) {
            T900PetValues v = {0, 0, 0, 0, 0, 0};
            apply_values_to_ui(&v);
        } else if (id == ID_BTN_LV5) {
            T900PetValues v = {25, 25, 3, 5, 0, 0};
            apply_values_to_ui(&v);
        } else if (id == ID_BTN_ALL) {
            T900PetValues v = {40, 40, 5, 8, 0, 1};
            apply_values_to_ui(&v);
        } else if (id == ID_BTN_MAX) {
            T900PetValues v = {999, 999, 99, 8, 0, 1};
            apply_values_to_ui(&v);
        }
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void get_default_sysinfo_path(wchar_t *out, size_t cap) {
    wchar_t exe[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (!slash) slash = wcsrchr(exe, L'/');
        if (slash) {
            *(slash + 1) = 0;
            _snwprintf(out, cap, L"%ssysinfo.bin", exe);
            return;
        }
    }
    _snwprintf(out, cap, L"sysinfo.bin");
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nCmdShow) {
    (void)hPrev;
    (void)lpCmdLine;
    (void)nCmdShow;

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) {
        int cli_moon = -1, cli_star = -1, cli_age = -1, cli_passed = -1, cli_story = -1, cli_clear = -1;
        wchar_t cli_path[MAX_PATH] = {0};
        get_default_sysinfo_path(cli_path, MAX_PATH);
        for (int i = 1; i < argc; i++) {
            if (wcscmp(argv[i], L"--moon") == 0 && i + 1 < argc) {
                cli_moon = _wtoi(argv[++i]);
            } else if (wcscmp(argv[i], L"--star") == 0 && i + 1 < argc) {
                cli_star = _wtoi(argv[++i]);
            } else if (wcscmp(argv[i], L"--age") == 0 && i + 1 < argc) {
                cli_age = _wtoi(argv[++i]);
            } else if (wcscmp(argv[i], L"--passed") == 0 && i + 1 < argc) {
                cli_passed = _wtoi(argv[++i]);
            } else if (wcscmp(argv[i], L"--story") == 0 && i + 1 < argc) {
                cli_story = _wtoi(argv[++i]);
            } else if (wcscmp(argv[i], L"--clear") == 0 && i + 1 < argc) {
                cli_clear = _wtoi(argv[++i]);
            } else if (argv[i][0] != L'-') {
                wcsncpy(cli_path, argv[i], MAX_PATH - 1);
            }
        }
        LocalFree(argv);
        if (cli_moon >= 0 || cli_star >= 0 || cli_age >= 0 || cli_passed >= 0 || cli_story >= 0 || cli_clear >= 0) {
            T900PetValues v = {0};
            if (!read_pet_from_file(cli_path, &v, NULL, 0)) return 1;
            if (cli_moon   >= 0) v.moon      = (uint32_t)cli_moon;
            if (cli_star   >= 0) v.star      = (uint32_t)cli_star;
            if (cli_age    >= 0) v.age       = (uint32_t)cli_age;
            if (cli_passed >= 0) v.passed    = (uint8_t)cli_passed;
            if (cli_story  >= 0) v.story     = (uint8_t)cli_story;
            if (cli_clear  >= 0) v.all_clear = cli_clear ? 1u : 0u;
            return write_pet_to_file(cli_path, &v, NULL, 0) ? 0 : 2;
        }
    } else if (argv) {
        LocalFree(argv);
    }

    WNDCLASSW wc = {0};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"BBKT900PetEditor";
    RegisterClassW(&wc);

    RECT rc = {0, 0, 476, 344};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"步步高 T900 宠物数值修改器",
        style | WS_VISIBLE, sx, sy, ww, wh, NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;

    HFONT font = CreateFontW(
        -14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        GB2312_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    if (!font) font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

    #define SETF(h) SendMessageW((h), WM_SETFONT, (WPARAM)font, TRUE)

    HWND l1 = CreateWindowExW(0, L"STATIC", L"存档文件 (sysinfo.bin)：",
        WS_CHILD | WS_VISIBLE, 16, 14, 220, 20, hwnd, NULL, hInst, NULL);
    SETF(l1);

    g_hPath = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 16, 36, 362, 26, hwnd, (HMENU)ID_EDIT_PATH, hInst, NULL);
    SETF(g_hPath);

    HWND bBrowse = CreateWindowExW(0, L"BUTTON", L"浏览...",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 384, 36, 76, 26, hwnd, (HMENU)ID_BTN_BROWSE, hInst, NULL);
    SETF(bBrowse);

    HWND grp = CreateWindowExW(0, L"BUTTON", L"T900 宠物与闯关数值 (智勇大闯关)",
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 16, 72, 444, 188, hwnd, NULL, hInst, NULL);
    SETF(grp);

    HWND lMoon = CreateWindowExW(0, L"STATIC", L"月亮数 (0 ~ 999)：",
        WS_CHILD | WS_VISIBLE, 30, 100, 130, 22, hwnd, NULL, hInst, NULL);
    SETF(lMoon);
    g_hMoon = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"0",
        WS_CHILD | WS_VISIBLE | ES_NUMBER, 162, 97, 82, 25, hwnd, (HMENU)ID_EDIT_MOON, hInst, NULL);
    SETF(g_hMoon);

    HWND lStar = CreateWindowExW(0, L"STATIC", L"星星数 (0 ~ 999)：",
        WS_CHILD | WS_VISIBLE, 254, 100, 128, 22, hwnd, NULL, hInst, NULL);
    SETF(lStar);
    g_hStar = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"0",
        WS_CHILD | WS_VISIBLE | ES_NUMBER, 384, 97, 62, 25, hwnd, (HMENU)ID_EDIT_STAR, hInst, NULL);
    SETF(g_hStar);

    HWND lAge = CreateWindowExW(0, L"STATIC", L"宠物年龄 (0 ~ 999)：",
        WS_CHILD | WS_VISIBLE, 30, 136, 130, 22, hwnd, NULL, hInst, NULL);
    SETF(lAge);
    g_hAge = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"0",
        WS_CHILD | WS_VISIBLE | ES_NUMBER, 162, 133, 82, 25, hwnd, (HMENU)ID_EDIT_AGE, hInst, NULL);
    SETF(g_hAge);

    HWND lPassed = CreateWindowExW(0, L"STATIC", L"已通关数 (0~8)：",
        WS_CHILD | WS_VISIBLE, 254, 136, 128, 22, hwnd, NULL, hInst, NULL);
    SETF(lPassed);
    g_hPassed = CreateWindowExW(0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
        384, 133, 62, 220, hwnd, (HMENU)ID_COMBO_PASSED, hInst, NULL);
    SETF(g_hPassed);
    for (int i = 0; i <= 8; i++) {
        wchar_t item[16];
        _snwprintf(item, 16, L"%d", i);
        SendMessageW(g_hPassed, CB_ADDSTRING, 0, (LPARAM)item);
    }

    HWND lStory = CreateWindowExW(0, L"STATIC", L"当前故事序号：",
        WS_CHILD | WS_VISIBLE, 30, 172, 130, 22, hwnd, NULL, hInst, NULL);
    SETF(lStory);
    g_hStory = CreateWindowExW(0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
        162, 169, 82, 220, hwnd, (HMENU)ID_COMBO_STORY, hInst, NULL);
    SETF(g_hStory);
    for (int i = 0; i <= 3; i++) {
        wchar_t item[24];
        _snwprintf(item, 24, (i == 0) ? L"故事 0 (默认)" : L"故事 %d", i);
        SendMessageW(g_hStory, CB_ADDSTRING, 0, (LPARAM)item);
    }

    g_hClear = CreateWindowExW(0, L"BUTTON", L"全部通关标志 (隐藏下关门槛)",
        WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
        254, 171, 194, 22, hwnd, (HMENU)ID_CHK_CLEAR, hInst, NULL);
    SETF(g_hClear);

    HWND bReset = CreateWindowExW(0, L"BUTTON", L"重置(0/0)",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 30, 212, 92, 28, hwnd, (HMENU)ID_BTN_RESET, hInst, NULL);
    HWND bLv5 = CreateWindowExW(0, L"BUTTON", L"第5关(25/25)",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 130, 212, 102, 28, hwnd, (HMENU)ID_BTN_LV5, hInst, NULL);
    HWND bAll = CreateWindowExW(0, L"BUTTON", L"全解锁(40/40)",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 240, 212, 106, 28, hwnd, (HMENU)ID_BTN_ALL, hInst, NULL);
    HWND bMax = CreateWindowExW(0, L"BUTTON", L"满值(999)",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 354, 212, 92, 28, hwnd, (HMENU)ID_BTN_MAX, hInst, NULL);
    SETF(bReset); SETF(bLv5); SETF(bAll); SETF(bMax);

    HWND bReload = CreateWindowExW(0, L"BUTTON", L"重新读取",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 16, 274, 110, 32, hwnd, (HMENU)ID_BTN_RELOAD, hInst, NULL);
    SETF(bReload);

    HWND bSave = CreateWindowExW(0, L"BUTTON", L"保存修改 (写入存档)",
        WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 260, 274, 200, 32, hwnd, (HMENU)ID_BTN_SAVE, hInst, NULL);
    SETF(bSave);

    g_hStatus = CreateWindowExW(0, L"STATIC", L"",
        WS_CHILD | WS_VISIBLE, 16, 314, 444, 20, hwnd, (HMENU)ID_LBL_STATUS, hInst, NULL);
    SETF(g_hStatus);

    get_default_sysinfo_path(g_file_path, MAX_PATH);
    SetWindowTextW(g_hPath, g_file_path);
    load_into_ui(hwnd, false);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DeleteObject(font);
    return 0;
}
