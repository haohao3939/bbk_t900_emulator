#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static int is_valid_83_char(wchar_t c) {
    if (c >= L'A' && c <= L'Z') return 1;
    if (c >= L'0' && c <= L'9') return 1;
    return wcschr(L"$%'-_@~`!(){}^#&", c) != NULL;
}

static int is_pure_upper_83(const wchar_t *name, uint8_t out83[11]) {
    const wchar_t *dot = wcsrchr(name, L'.');
    const wchar_t *first_dot = wcschr(name, L'.');
    if (dot != first_dot) return 0; /* multiple dots */
    size_t base_len = dot ? (size_t)(dot - name) : wcslen(name);
    size_t ext_len = dot ? wcslen(dot + 1) : 0;
    if (base_len == 0 || base_len > 8 || ext_len > 3) return 0;
    memset(out83, ' ', 11);
    for (size_t i = 0; i < base_len; i++) {
        if (!is_valid_83_char(name[i])) return 0;
        out83[i] = (uint8_t)name[i];
    }
    if (dot) {
        for (size_t i = 0; i < ext_len; i++) {
            if (!is_valid_83_char(dot[1 + i])) return 0;
            out83[8 + i] = (uint8_t)dot[1 + i];
        }
    }
    return 1;
}

static uint8_t lfn_checksum(const uint8_t name83[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + name83[i]);
    }
    return sum;
}

static int wcs_ieq(const wchar_t *a, const wchar_t *b) {
    return _wcsicmp(a, b) == 0;
}

static void extract_83_wname(const uint8_t *ent, wchar_t *out, size_t out_cap) {
    size_t pos = 0;
    int base_end = 8;
    while (base_end > 0 && ent[base_end - 1] == ' ') base_end--;
    for (int i = 0; i < base_end && pos + 1 < out_cap; i++) out[pos++] = (wchar_t)ent[i];
    int ext_end = 3;
    while (ext_end > 0 && ent[8 + ext_end - 1] == ' ') ext_end--;
    if (ext_end > 0 && pos + 1 < out_cap) {
        out[pos++] = L'.';
        for (int i = 0; i < ext_end && pos + 1 < out_cap; i++) out[pos++] = (wchar_t)ent[8 + i];
    }
    out[pos] = 0;
}

static void free_fat_chain(uint8_t *fat, uint32_t max_clus, uint16_t start_clus) {
    uint32_t c = start_clus;
    uint32_t guard = 0;
    while (c >= 2 && c < max_clus && guard++ < max_clus) {
        uint16_t nxt = rd16(fat + c * 2);
        wr16(fat + c * 2, 0);
        if (nxt >= 0xFFF8u || nxt == 0) break;
        c = nxt;
    }
}

static void remove_existing_file(uint8_t *root, uint32_t root_entries, uint8_t *fat, uint32_t max_clus, const wchar_t *target) {
    wchar_t lfn_buf[260];
    int has_lfn = 0;
    uint8_t lfn_sum = 0;
    uint32_t lfn_start = 0;

    for (uint32_t i = 0; i < root_entries; i++) {
        uint8_t *e = root + i * 32;
        if (e[0] == 0x00) break;
        if (e[0] == 0xE5) { has_lfn = 0; continue; }
        if (e[11] == 0x0F) {
            uint8_t seq = e[0];
            uint8_t idx = (uint8_t)(seq & 0x1Fu);
            if (seq & 0x40u) {
                wmemset(lfn_buf, 0, 260);
                has_lfn = 1;
                lfn_sum = e[13];
                lfn_start = i;
            }
            if (has_lfn && idx >= 1 && idx <= 20 && e[13] == lfn_sum) {
                size_t base = (size_t)(idx - 1) * 13;
                const int offs[13] = {1,3,5,7,9, 14,16,18,20,22,24, 28,30};
                for (int k = 0; k < 13 && base + k < 259; k++) {
                    uint16_t ch = rd16(e + offs[k]);
                    if (ch == 0xFFFFu) ch = 0;
                    lfn_buf[base + k] = (wchar_t)ch;
                }
            } else {
                has_lfn = 0;
            }
            continue;
        }
        if (e[11] & 0x08) { has_lfn = 0; continue; } /* volume label */

        wchar_t sname[32];
        extract_83_wname(e, sname, 32);
        int match = 0;
        if (has_lfn && lfn_checksum(e) == lfn_sum && wcs_ieq(lfn_buf, target)) {
            match = 1;
        } else if (wcs_ieq(sname, target)) {
            match = 1;
        }
        if (match) {
            uint16_t sc = rd16(e + 26);
            if (sc >= 2) free_fat_chain(fat, max_clus, sc);
            uint32_t del_from = (has_lfn && lfn_checksum(e) == lfn_sum) ? lfn_start : i;
            for (uint32_t d = del_from; d <= i; d++) {
                root[d * 32] = 0xE5;
            }
        }
        has_lfn = 0;
    }
}

static int alias_exists(const uint8_t *root, uint32_t root_entries, const uint8_t name83[11]) {
    for (uint32_t i = 0; i < root_entries; i++) {
        const uint8_t *e = root + i * 32;
        if (e[0] == 0x00) break;
        if (e[0] == 0xE5 || e[11] == 0x0F) continue;
        if (memcmp(e, name83, 11) == 0) return 1;
    }
    return 0;
}

static void make_unique_alias(const uint8_t *root, uint32_t root_entries, const wchar_t *target, uint8_t out83[11]) {
    uint8_t ext[3] = {' ', ' ', ' '};
    const wchar_t *dot = wcsrchr(target, L'.');
    if (dot) {
        dot++;
        int k = 0;
        for (int i = 0; dot[i] && k < 3; i++) {
            wchar_t c = towupper(dot[i]);
            if (is_valid_83_char(c)) ext[k++] = (uint8_t)c;
        }
    }
    for (int n = 1; n <= 9999; n++) {
        char base[16];
        snprintf(base, sizeof(base), "T8F%04d~", n); /* 8 chars: T8F0001~ */
        memcpy(out83, base, 8);
        memcpy(out83 + 8, ext, 3);
        if (!alias_exists(root, root_entries, out83)) return;
    }
    memcpy(out83, "T8FALLBK", 8);
    memcpy(out83 + 8, ext, 3);
}

static int expand512(const wchar_t *img_path) {
    FILE *img = _wfopen(img_path, L"r+b");
    if (!img) { _wperror(L"fopen img"); return 1; }

    uint8_t mbr[512], bpb[512];
    if (fread(mbr, 1, 512, img) != 512) { fprintf(stderr, "Failed to read MBR\n"); fclose(img); return 1; }
    _fseeki64(img, 32LL * 512LL, SEEK_SET);
    if (fread(bpb, 1, 512, img) != 512 || bpb[510] != 0x55 || bpb[511] != 0xAA) {
        fprintf(stderr, "Invalid FAT16 BPB at LBA 32\n");
        fclose(img);
        return 1;
    }

    uint16_t bps = rd16(bpb + 11);
    uint8_t  spc = bpb[13];
    uint16_t rsvd = rd16(bpb + 14);
    uint8_t  nfats = bpb[16];
    uint16_t root_ent = rd16(bpb + 17);
    uint16_t fat_secs = rd16(bpb + 22);
    if (bps != 512 || spc != 16 || nfats != 2 || fat_secs < 512 || root_ent == 0) {
        fprintf(stderr, "Unexpected BPB geometry (bps=%u spc=%u nfats=%u fat_secs=%u)\n",
                bps, spc, nfats, fat_secs);
        fclose(img);
        return 1;
    }

    uint32_t new_secs = 1048544u; /* 0x100000 - 32 -> 65438 clusters (< 65525, standard FAT16) */
    wr32(mbr + 458, new_secs);
    wr16(bpb + 19, 0);
    wr32(bpb + 32, new_secs);

    _fseeki64(img, 0, SEEK_SET);
    fwrite(mbr, 1, 512, img);
    _fseeki64(img, 32LL * 512LL, SEEK_SET);
    fwrite(bpb, 1, 512, img);

    _fseeki64(img, 0, SEEK_END);
    uint64_t cur_sz = (uint64_t)_ftelli64(img);
    uint64_t target_sz = 512ULL * 1048576ULL;
    if (cur_sz < target_sz) {
        uint8_t zero = 0;
        _fseeki64(img, (long long)(target_sz - 1ULL), SEEK_SET);
        fwrite(&zero, 1, 1, img);
    }
    fclose(img);
    printf("Expanded %ls to 512 MB (tot32=%u sectors, rsvd=%u, fat_secs=%u)\n",
           img_path, new_secs, rsvd, fat_secs);
    return 0;
}

int main(void) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;

    if (argc == 3 && wcscmp(argv[1], L"-expand512") == 0) {
        int rc = expand512(argv[2]);
        LocalFree(argv);
        return rc;
    }

    if (argc < 4) {
        fprintf(stderr, "Usage:\n  fat16_inject -expand512 <disk.img>\n  fat16_inject <disk.img> <host_file> <target_name>\n");
        LocalFree(argv);
        return 1;
    }

    const wchar_t *img_path = argv[1];
    const wchar_t *src_path = argv[2];
    const wchar_t *target_name = argv[3];

    FILE *img = _wfopen(img_path, L"r+b");
    if (!img) { _wperror(L"fopen img"); LocalFree(argv); return 1; }
    FILE *src = _wfopen(src_path, L"rb");
    if (!src) { _wperror(L"fopen src"); fclose(img); LocalFree(argv); return 1; }

    _fseeki64(src, 0, SEEK_END);
    uint64_t fsize64 = (uint64_t)_ftelli64(src);
    _fseeki64(src, 0, SEEK_SET);
    if (fsize64 > 0xFFFFFFFFULL) {
        fprintf(stderr, "File too large\n");
        fclose(src); fclose(img); LocalFree(argv);
        return 1;
    }
    uint32_t fsize = (uint32_t)fsize64;

    uint8_t bpb[512];
    _fseeki64(img, 32LL * 512LL, SEEK_SET);
    if (fread(bpb, 1, 512, img) != 512 || bpb[510] != 0x55 || bpb[511] != 0xAA) {
        fprintf(stderr, "Invalid FAT16 BPB at LBA 32\n");
        fclose(src); fclose(img); LocalFree(argv);
        return 1;
    }

    uint16_t bytes_per_sec = rd16(bpb + 11);
    uint8_t  sec_per_clus  = bpb[13];
    uint16_t rsvd_secs     = rd16(bpb + 14);
    uint8_t  num_fats      = bpb[16];
    uint16_t root_entries  = rd16(bpb + 17);
    uint16_t tot16         = rd16(bpb + 19);
    uint16_t fat_secs      = rd16(bpb + 22);
    uint32_t tot32         = rd32(bpb + 32);
    uint32_t tot_secs      = tot16 ? (uint32_t)tot16 : tot32;

    uint32_t bpb_lba   = 32;
    uint32_t fat1_lba  = bpb_lba + rsvd_secs;
    uint32_t fat2_lba  = fat1_lba + fat_secs;
    uint32_t root_lba  = fat1_lba + (uint32_t)num_fats * fat_secs;
    uint32_t root_secs = ((uint32_t)root_entries * 32u + bytes_per_sec - 1u) / bytes_per_sec;
    uint32_t data_lba  = root_lba + root_secs;

    uint32_t used_meta_secs = (uint32_t)rsvd_secs + (uint32_t)num_fats * fat_secs + root_secs;
    if (tot_secs <= used_meta_secs) {
        fprintf(stderr, "Invalid tot_secs=%u\n", tot_secs);
        fclose(src); fclose(img); LocalFree(argv);
        return 1;
    }
    uint32_t data_secs  = tot_secs - used_meta_secs;
    uint32_t total_clus = data_secs / sec_per_clus;
    uint32_t max_clus   = total_clus + 2u;
    uint32_t fat_bytes  = (uint32_t)fat_secs * bytes_per_sec;
    if (max_clus > 0xFFF5u) max_clus = 0xFFF5u;
    if (max_clus > fat_bytes / 2u) max_clus = fat_bytes / 2u;

    uint32_t clus_bytes = (uint32_t)bytes_per_sec * sec_per_clus;
    uint32_t need_clus  = (fsize + clus_bytes - 1u) / clus_bytes;
    if (need_clus == 0) need_clus = 1;

    uint8_t *fat = (uint8_t *)malloc(fat_bytes);
    uint32_t root_bytes = root_secs * bytes_per_sec;
    uint8_t *root = (uint8_t *)malloc(root_bytes);
    if (!fat || !root) {
        fprintf(stderr, "Out of memory\n");
        free(fat); free(root); fclose(src); fclose(img); LocalFree(argv);
        return 1;
    }

    _fseeki64(img, (long long)fat1_lba * bytes_per_sec, SEEK_SET);
    fread(fat, 1, fat_bytes, img);
    _fseeki64(img, (long long)root_lba * bytes_per_sec, SEEK_SET);
    fread(root, 1, root_bytes, img);

    /* Remove previous version of same filename if present */
    remove_existing_file(root, root_entries, fat, max_clus, target_name);

    /* Allocate free clusters (non-contiguous supported) */
    uint16_t *chain = (uint16_t *)malloc((size_t)need_clus * sizeof(uint16_t));
    uint32_t found = 0;
    for (uint32_t c = 2; c < max_clus && found < need_clus; c++) {
        if (rd16(fat + c * 2) == 0) {
            chain[found++] = (uint16_t)c;
        }
    }
    if (found < need_clus) {
        fprintf(stderr, "Not enough free clusters (need %u, found %u)\n", need_clus, found);
        free(chain); free(fat); free(root); fclose(src); fclose(img); LocalFree(argv);
        return 1;
    }

    for (uint32_t i = 0; i < need_clus; i++) {
        uint16_t val = (i + 1 < need_clus) ? chain[i + 1] : 0xFFFFu;
        wr16(fat + chain[i] * 2, val);
    }

    /* Prepare directory entries */
    uint8_t name83[11];
    int pure83 = is_pure_upper_83(target_name, name83);
    size_t tlen = wcslen(target_name);
    uint32_t n_lfn = pure83 ? 0u : (uint32_t)((tlen + 12u) / 13u);
    if (!pure83) {
        make_unique_alias(root, root_entries, target_name, name83);
    }
    uint32_t need_slots = n_lfn + 1u;

    int slot = -1;
    uint32_t run = 0;
    for (uint32_t i = 0; i < root_entries; i++) {
        uint8_t b0 = root[i * 32];
        if (b0 == 0x00 || b0 == 0xE5) {
            if (run == 0) slot = (int)i;
            run++;
            if (run == need_slots) break;
        } else {
            run = 0;
        }
    }
    if (run < need_slots || slot < 0) {
        fprintf(stderr, "Root directory full (need %u contiguous slots)\n", need_slots);
        free(chain); free(fat); free(root); fclose(src); fclose(img); LocalFree(argv);
        return 1;
    }

    /* Write FAT1 & FAT2 */
    _fseeki64(img, (long long)fat1_lba * bytes_per_sec, SEEK_SET);
    fwrite(fat, 1, fat_bytes, img);
    if (num_fats >= 2) {
        _fseeki64(img, (long long)fat2_lba * bytes_per_sec, SEEK_SET);
        fwrite(fat, 1, fat_bytes, img);
    }
    free(fat);

    /* Write file data cluster by cluster */
    uint8_t *buf = (uint8_t *)malloc(clus_bytes);
    uint32_t rem = fsize;
    for (uint32_t i = 0; i < need_clus; i++) {
        uint32_t chunk = rem < clus_bytes ? rem : clus_bytes;
        memset(buf, 0, clus_bytes);
        if (chunk > 0) fread(buf, 1, chunk, src);
        uint64_t data_off = ((uint64_t)data_lba + (uint64_t)(chain[i] - 2u) * sec_per_clus) * bytes_per_sec;
        _fseeki64(img, (long long)data_off, SEEK_SET);
        fwrite(buf, 1, clus_bytes, img);
        rem -= chunk;
    }
    free(buf);
    fclose(src);

    /* Write LFN entries if needed */
    if (n_lfn > 0) {
        uint8_t sum = lfn_checksum(name83);
        const int offs[13] = {1,3,5,7,9, 14,16,18,20,22,24, 28,30};
        for (uint32_t j = 0; j < n_lfn; j++) {
            uint32_t ord = n_lfn - j; /* reverse order */
            uint8_t *le = root + ((uint32_t)slot + j) * 32;
            memset(le, 0, 32);
            le[0] = (uint8_t)(ord | ((j == 0) ? 0x40u : 0u));
            le[11] = 0x0F;
            le[12] = 0;
            le[13] = sum;
            wr16(le + 26, 0);
            size_t base = (size_t)(ord - 1u) * 13u;
            for (int k = 0; k < 13; k++) {
                size_t idx = base + (size_t)k;
                uint16_t ch;
                if (idx < tlen) ch = (uint16_t)target_name[idx];
                else if (idx == tlen) ch = 0x0000u;
                else ch = 0xFFFFu;
                wr16(le + offs[k], ch);
            }
        }
    }

    /* Write 8.3 directory entry */
    uint8_t *ent = root + ((uint32_t)slot + n_lfn) * 32;
    memset(ent, 0, 32);
    memcpy(ent, name83, 11);
    ent[11] = 0x20;
    wr16(ent + 16, 0x3C21u); /* 2010-01-01 */
    wr16(ent + 24, 0x3C21u);
    wr16(ent + 26, chain[0]);
    wr32(ent + 28, fsize);

    _fseeki64(img, (long long)root_lba * bytes_per_sec, SEEK_SET);
    fwrite(root, 1, root_bytes, img);

    printf("Injected [%ls] (8.3=%.11s, lfn=%u): %u bytes, %u clusters (start=%u)\n",
           target_name, name83, n_lfn, fsize, need_clus, chain[0]);

    free(chain);
    free(root);
    fclose(img);
    LocalFree(argv);
    return 0;
}
