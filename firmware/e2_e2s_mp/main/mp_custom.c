/* mp_custom.c — 定制四合一核心模块（纯 C11，零动态堆分配）。
 *
 * 包含：
 *   1. 四卡片主桌面【应用】【小说】【音乐】【设置】
 *   2. 复刻原版手感【单词】模块（看英想中 / 看中想英强反白区分 + 双语例句翻页 + 改判 + 生词本）
 *   3. 省电【音乐】模块（进度条每 5 秒局刷；ES8311/I2S 驱动在 mp_audio.c）
 *   4. 固定 10 槽锁屏壁纸（SD 上传 lock.bin / lock1..9.bin，空槽显示「空槽 N」占位）
 *   5. 5 款高颜值 1-bit 锁屏时钟表盘（极简大字 / 壁纸悬浮卡 / 复古电子表 / 国风书斋历 / 极客仪表盘）
 *   6. 安全只读探测原厂 OTA 槽与 /sdcard/bk 目录（BLE 0x60..0x62，绝不写入任何字节）
 */
#include "mp_custom.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mp_ble.h"
#endif

#include "gfx.h"
#include "mp_audio.h"
#include "mp_font.h"
#include "mp_store.h"

mp_custom_state_t mp_custom;

/* ================================================================== *
 * 1. 词条数据结构（词条文本驻留 Flash DROM，零 RAM 占用）
 * ================================================================== */
typedef struct {
    const char *word;
    const char *phon;
    const char *mean;
    const char *ex1_en;
    const char *ex1_cn;
    const char *ex2_en;
    const char *ex2_cn;
} mp_vocab_word_t;

/* 动态 SD 卡曲库（/sdcard/music 目录 .wav/.ima）与 SD/原厂词书（/sdcard/vocab 目录 txt, /sdcard/bk/bk0, bk1） */
#define SD_MUSIC_MAX 24u
#define SD_VOCAB_BOOK_MAX 8u
#define DYN_WORD_MAX 32u

typedef struct {
    char title[40];
    char path[96];
} sd_music_item_t;

typedef struct {
    char name[36];
    char path[96];
    uint8_t is_stock_dir;
} sd_vocab_book_t;

typedef struct {
    char word[28];
    char phon[24];
    char zh[64];
    char ex1_en[72];
    char ex1_zh[72];
    char ex2_en[72];
    char ex2_zh[72];
} dyn_vocab_buf_t;

static sd_music_item_t s_sd_music[SD_MUSIC_MAX];
static uint8_t s_sd_music_cnt;
static sd_vocab_book_t s_sd_vocab[SD_VOCAB_BOOK_MAX];
static uint8_t s_sd_vocab_cnt;
static dyn_vocab_buf_t s_dyn_bufs[DYN_WORD_MAX];
static mp_vocab_word_t s_dyn_views[DYN_WORD_MAX];
static uint8_t s_dyn_cnt;

/* 当前词书的学习进度位图（bit i = 第 i 个已加载词条）。 */
static uint32_t s_vocab_key;
static uint32_t s_vocab_known;
static uint32_t s_vocab_wrong;
static uint32_t vocab_path_key(const char *path);

static bool has_ext_ci(const char *name, const char *ext)
{
    size_t nl = strlen(name), el = strlen(ext);
    if (nl <= el) return false;
    const char *p = name + (nl - el);
    for (size_t i = 0; i < el; i++) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)ext[i])) return false;
    }
    return true;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void strip_ext(const char *src, char *dst, size_t cap)
{
    copy_str(dst, cap, src);
    char *dot = strrchr(dst, '.');
    if (dot && dot != dst) *dot = '\0';
}

static bool dir_has_files(const char *dir_path)
{
    DIR *d = opendir(dir_path);
    if (!d) return false;
    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] != '.') { found = true; break; }
    }
    closedir(d);
    return found;
}

/* 原厂词书槽 /sdcard/bk/bk0、bk1：老固件按目录识别，若实际是普通文件同样接受。 */
static bool stock_book_present(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (S_ISREG(st.st_mode)) return st.st_size > 0;
    if (S_ISDIR(st.st_mode)) return dir_has_files(path);
    return false;
}

static bool stock_scan_skip_ext(const char *name)
{
    static const char *const k_skip[] = {
        ".mp3", ".wav", ".ima", ".m4a", ".aac", ".ogg", ".flac",
        ".ttf", ".otf", ".png", ".jpg", ".jpeg", ".bmp", ".gif",
    };
    for (size_t i = 0; i < sizeof(k_skip) / sizeof(k_skip[0]); i++) {
        if (has_ext_ci(name, k_skip[i])) return true;
    }
    return false;
}

void mp_custom_rescan_media(void)
{
    s_sd_music_cnt = 0;
    DIR *dm = opendir("/sdcard/music");
    if (dm) {
        struct dirent *ent;
        while ((ent = readdir(dm)) != NULL && s_sd_music_cnt < SD_MUSIC_MAX) {
            if (ent->d_name[0] == '.') continue;
            if (!has_ext_ci(ent->d_name, ".wav") && !has_ext_ci(ent->d_name, ".ima")) continue;
            strip_ext(ent->d_name, s_sd_music[s_sd_music_cnt].title, sizeof(s_sd_music[0].title));
            snprintf(s_sd_music[s_sd_music_cnt].path, sizeof(s_sd_music[0].path),
                     "/sdcard/music/%.72s", ent->d_name);
            s_sd_music_cnt++;
        }
        closedir(dm);
    }

    s_sd_vocab_cnt = 0;
    /* 1) 扫描用户通过 App 导入的词书 (/sdcard/vocab 目录 txt / csv) */
    DIR *dv = opendir("/sdcard/vocab");
    if (dv) {
        struct dirent *ent;
        while ((ent = readdir(dv)) != NULL && s_sd_vocab_cnt < SD_VOCAB_BOOK_MAX) {
            if (ent->d_name[0] == '.') continue;
            if (!has_ext_ci(ent->d_name, ".txt") && !has_ext_ci(ent->d_name, ".csv")) continue;
            strip_ext(ent->d_name, s_sd_vocab[s_sd_vocab_cnt].name, sizeof(s_sd_vocab[0].name));
            snprintf(s_sd_vocab[s_sd_vocab_cnt].path, sizeof(s_sd_vocab[0].path),
                     "/sdcard/vocab/%.72s", ent->d_name);
            s_sd_vocab[s_sd_vocab_cnt].is_stock_dir = 0;
            s_sd_vocab_cnt++;
        }
        closedir(dv);
    }
    /* 2) 自动识别原厂词书 /sdcard/bk/bk0 与 /sdcard/bk/bk1（文件或目录均可） */
    static const char *const k_bk_dirs[2] = { "/sdcard/bk/bk0", "/sdcard/bk/bk1" };
    static const char *const k_bk_labels[2] = { "原厂词书 1 (bk0)", "原厂词书 2 (bk1)" };
    for (int i = 0; i < 2 && s_sd_vocab_cnt < SD_VOCAB_BOOK_MAX; i++) {
        if (stock_book_present(k_bk_dirs[i])) {
            snprintf(s_sd_vocab[s_sd_vocab_cnt].name, sizeof(s_sd_vocab[0].name), "%s", k_bk_labels[i]);
            snprintf(s_sd_vocab[s_sd_vocab_cnt].path, sizeof(s_sd_vocab[0].path), "%s", k_bk_dirs[i]);
            s_sd_vocab[s_sd_vocab_cnt].is_stock_dir = 1;
            s_sd_vocab_cnt++;
        }
    }
}

static void bind_dyn_view(uint8_t idx)
{
    dyn_vocab_buf_t *b = &s_dyn_bufs[idx];
    s_dyn_views[idx].word   = b->word;
    s_dyn_views[idx].phon   = b->phon;
    s_dyn_views[idx].mean   = b->zh;
    s_dyn_views[idx].ex1_en = b->ex1_en[0] ? b->ex1_en : "Practice this word in daily reading.";
    s_dyn_views[idx].ex1_cn = b->ex1_zh[0] ? b->ex1_zh : "在日常阅读中反复巩固该词。";
    s_dyn_views[idx].ex2_en = b->ex2_en[0] ? b->ex2_en : b->word;
    s_dyn_views[idx].ex2_cn = b->ex2_zh[0] ? b->ex2_zh : b->zh;
}

static uint8_t load_vocab_txt(const char *path)
{
    s_dyn_cnt = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    char line[256];
    while (s_dyn_cnt < DYN_WORD_MAX && fgets(line, (int)sizeof(line), fp)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' ')) {
            line[--n] = '\0';
        }
        char *p = line;
        /* 跳过 UTF-8 BOM */
        if ((uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) p += 3;
        if (!p[0] || p[0] == '#') continue;

        char sep = strchr(p, '\t') ? '\t' : (strchr(p, '|') ? '|' : ',');
        char *f[5] = { NULL, NULL, NULL, NULL, NULL };
        int fi = 0;
        f[fi++] = p;
        for (char *q = p; *q && fi < 5; q++) {
            if (*q == sep) {
                *q = '\0';
                f[fi++] = q + 1;
            }
        }
        if (!f[0] || !f[0][0]) continue;
        dyn_vocab_buf_t *b = &s_dyn_bufs[s_dyn_cnt];
        memset(b, 0, sizeof(*b));
        copy_str(b->word, sizeof(b->word), f[0]);
        if (fi >= 3) {
            copy_str(b->phon, sizeof(b->phon), f[1]);
            copy_str(b->zh, sizeof(b->zh), f[2]);
            if (fi >= 4) copy_str(b->ex1_en, sizeof(b->ex1_en), f[3]);
            if (fi >= 5) copy_str(b->ex1_zh, sizeof(b->ex1_zh), f[4]);
        } else if (fi == 2) {
            copy_str(b->phon, sizeof(b->phon), "/.../");
            copy_str(b->zh, sizeof(b->zh), f[1]);
        } else {
            copy_str(b->phon, sizeof(b->phon), "/.../");
            copy_str(b->zh, sizeof(b->zh), f[0]);
        }
        bind_dyn_view(s_dyn_cnt);
        s_dyn_cnt++;
    }
    fclose(fp);
    return s_dyn_cnt;
}

static bool is_ascii_word(const char *s, size_t len)
{
    if (len < 3 || len > 22) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '\'')) return false;
    }
    return (s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z');
}

/* 从一段原始数据中提取相邻的英文词条与 UTF-8 中文释义块，追加到 s_dyn_bufs。 */
static void scan_vocab_blob(const uint8_t *buf, size_t got)
{
    size_t i = 0;
    while (i + 4 < got && s_dyn_cnt < DYN_WORD_MAX) {
        if (!((buf[i] >= 'a' && buf[i] <= 'z') ||
              (buf[i] >= 'A' && buf[i] <= 'Z'))) {
            i++;
            continue;
        }
        size_t ws = i;
        while (i < got && ((buf[i] >= 'a' && buf[i] <= 'z') ||
                           (buf[i] >= 'A' && buf[i] <= 'Z') ||
                           buf[i] == '-' || buf[i] == '\'')) {
            i++;
        }
        size_t wlen = i - ws;
        if (!is_ascii_word((const char *)(buf + ws), wlen)) continue;
        /* 向后 160 字节内查找 UTF-8 中文释义（0xE4..0xE9 开头） */
        size_t lim = (i + 160 < got) ? (i + 160) : got;
        size_t zs = 0;
        for (size_t j = i; j + 2 < lim; j++) {
            if (buf[j] >= 0xE4u && buf[j] <= 0xE9u &&
                (buf[j + 1] & 0xC0u) == 0x80u && (buf[j + 2] & 0xC0u) == 0x80u) {
                zs = j;
                break;
            }
        }
        if (zs == 0) continue;
        size_t ze = zs;
        while (ze < lim && ze - zs < 56 && buf[ze] >= 0x20u) ze++;
        if (ze <= zs) continue;

        dyn_vocab_buf_t *b = &s_dyn_bufs[s_dyn_cnt];
        memset(b, 0, sizeof(*b));
        if (wlen >= sizeof(b->word)) wlen = sizeof(b->word) - 1u;
        memcpy(b->word, buf + ws, wlen);
        b->word[wlen] = '\0';
        snprintf(b->phon, sizeof(b->phon), "/原厂词库/");
        size_t zlen = ze - zs;
        if (zlen >= sizeof(b->zh)) zlen = sizeof(b->zh) - 1u;
        memcpy(b->zh, buf + zs, zlen);
        b->zh[zlen] = '\0';
        bind_dyn_view(s_dyn_cnt);
        s_dyn_cnt++;
        i = ze;
    }
}

static void scan_vocab_file(const char *path)
{
    static uint8_t s_scan_buf[16384];
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    size_t got = fread(s_scan_buf, 1, sizeof(s_scan_buf) - 1u, fp);
    fclose(fp);
    s_scan_buf[got] = 0;
    scan_vocab_blob(s_scan_buf, got);
}

/* 原厂词书：bk0/bk1 既可能是普通文件，也可能是包含若干文件的目录。 */
static uint8_t load_vocab_stock_path(const char *path)
{
    s_dyn_cnt = 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    if (S_ISREG(st.st_mode)) {
        scan_vocab_file(path);
        return s_dyn_cnt;
    }
    if (!S_ISDIR(st.st_mode)) return 0;

    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s_dyn_cnt < DYN_WORD_MAX) {
        if (ent->d_name[0] == '.') continue;
        if (stock_scan_skip_ext(ent->d_name)) continue;
        char cand[160];
        snprintf(cand, sizeof(cand), "%.48s/%.80s", path, ent->d_name);
        struct stat fst;
        if (stat(cand, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size <= 0) continue;
        scan_vocab_file(cand);
    }
    closedir(d);
    return s_dyn_cnt;
}

static const mp_vocab_word_t k_empty_word = { "", "", "", "", "", "", "" };

static const mp_vocab_word_t *get_vocab_word(uint8_t gid)
{
    if (s_dyn_cnt == 0u) {
        return &k_empty_word;
    }
    return &s_dyn_views[(gid & 0x7Fu) % s_dyn_cnt];
}

static const char *const k_clock_names[MP_CLOCK_STYLE_COUNT] = {
    "极简大字",
    "壁纸悬浮卡",
    "复古电子表",
    "国风书斋历",
    "极客仪表盘",
};

static const char *const k_music_modes[3] = {
    "列表循环",
    "单曲循环",
    "随机播放",
};

/* ================================================================== *
 * 2. 绘图辅助原语（圆角框、点线、7段数码管、分段条、自动换行）
 * ================================================================== */
static void rrect_frame(uint8_t *fb, int x, int y, int w, int h, int black)
{
    if (w < 4 || h < 4) {
        gfx_frame(fb, x, y, w, h, black);
        return;
    }
    gfx_hline(fb, x + 1, x + w - 2, y, black);
    gfx_hline(fb, x + 1, x + w - 2, y + h - 1, black);
    gfx_vline(fb, x, y + 1, y + h - 2, black);
    gfx_vline(fb, x + w - 1, y + 1, y + h - 2, black);
}

static void rrect_fill(uint8_t *fb, int x, int y, int w, int h, int black)
{
    if (w <= 0 || h <= 0) return;
    if (w < 4 || h < 4) {
        gfx_rect(fb, x, y, w, h, black);
        return;
    }
    gfx_hline(fb, x + 1, x + w - 2, y, black);
    for (int j = 1; j < h - 1; j++) {
        gfx_hline(fb, x, x + w - 1, y + j, black);
    }
    gfx_hline(fb, x + 1, x + w - 2, y + h - 1, black);
}

static void dotted_hline(uint8_t *fb, int x0, int x1, int y)
{
    for (int x = x0; x <= x1; x += 3) {
        gfx_px(fb, x, y, 1);
    }
}

static void draw_seg_bar(uint8_t *fb, int x, int y, int w, int h, int pct)
{
    rrect_frame(fb, x, y, w, h, 1);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int inner = w - 4;
    int fill = (inner * pct + 50) / 100;
    for (int dx = 0; dx < fill; dx++) {
        if ((dx % 4) != 3) {
            gfx_vline(fb, x + 2 + dx, y + 2, y + h - 3, 1);
        }
    }
}

static const uint8_t k_seg7[10] = {
    0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f
};

static void seg7_h(uint8_t *fb, int x, int y, int len, int t, int black)
{
    for (int r = 0; r < t; r++) {
        int inset = (r < t - 1 - r) ? r : (t - 1 - r);
        gfx_hline(fb, x + inset, x + len - 1 - inset, y + r, black);
    }
}

static void seg7_v(uint8_t *fb, int x, int y, int len, int t, int black)
{
    for (int c = 0; c < t; c++) {
        int inset = (c < t - 1 - c) ? c : (t - 1 - c);
        gfx_vline(fb, x + c, y + inset, y + len - 1 - inset, black);
    }
}

static void draw_seg7_digit(uint8_t *fb, int x, int y, int w, int h, int t,
                            int digit, int black)
{
    uint8_t m = k_seg7[digit % 10];
    int half = h / 2;
    if (m & 0x01) seg7_h(fb, x + 2, y, w - 4, t, black);
    if (m & 0x02) seg7_v(fb, x + w - t, y + 2, half - 2, t, black);
    if (m & 0x04) seg7_v(fb, x + w - t, y + half + 1, h - half - 2, t, black);
    if (m & 0x08) seg7_h(fb, x + 2, y + h - t, w - 4, t, black);
    if (m & 0x10) seg7_v(fb, x, y + half + 1, h - half - 2, t, black);
    if (m & 0x20) seg7_v(fb, x, y + 2, half - 2, t, black);
    if (m & 0x40) seg7_h(fb, x + 2, y + half - t / 2, w - 4, t, black);
}

static void draw_seg7_pair(uint8_t *fb, int x, int y, int dw, int dh, int t,
                           int gap, int val, int black)
{
    if (val < 0) val = 0;
    draw_seg7_digit(fb, x, y, dw, dh, t, (val / 10) % 10, black);
    draw_seg7_digit(fb, x + dw + gap, y, dw, dh, t, val % 10, black);
}

static void draw_note_icon(uint8_t *fb, int x, int y)
{
    static const uint16_t rows[11] = {
        0x01e, 0x012, 0x012, 0x012, 0x012, 0x012,
        0x072, 0x0f6, 0x0f7, 0x063, 0x000
    };
    for (int r = 0; r < 11; r++) {
        for (int c = 0; c < 10; c++) {
            if (rows[r] & (uint16_t)(0x200u >> c)) {
                gfx_px(fb, x + c, y + r, 1);
            }
        }
    }
}

static void draw_simple_status(uint8_t *fb, const mp_ui_state_t *st,
                               const char *left, const char *mid, bool line)
{
    if (left && left[0]) {
        mp_utf8_draw_px(fb, 8, 3, left, 12, 110, 1);
    }
    char tbuf[12];
    const char *center = mid;
    if (!center) {
        snprintf(tbuf, sizeof(tbuf), "%02u:%02u",
                 (unsigned)(st->hour % 24u), (unsigned)(st->min % 60u));
        center = tbuf;
    }
    if (center && center[0]) {
        int cw = mp_utf8_width_px(center, 12);
        mp_utf8_draw_px(fb, (MP_FB_W - cw) / 2, 3, center, 12, 100, 1);
    }
    if (mp_custom.music_playing) {
        draw_note_icon(fb, 181, 3);
    }
    mp_ui_battery(fb, MP_BATT_X, MP_BATT_Y, st->battery, st->battery_valid, st->charging);
    if (line) {
        gfx_hline(fb, 0, MP_FB_W - 1, MP_RULE_Y, 1);
    }
}

static void draw_bottom_hint_str(uint8_t *fb, const char *utf8)
{
    gfx_hline(fb, 0, MP_FB_W - 1, 103, 1);
    mp_utf8_draw_center_px(fb, 107, utf8, 10, 1);
}

static int utf8_step(const uint8_t *p, uint32_t *cp)
{
    if (p[0] < 0x80u) { *cp = p[0]; return 1; }
    if ((p[0] & 0xE0u) == 0xC0u && p[1]) {
        *cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        return 2;
    }
    if ((p[0] & 0xF0u) == 0xE0u && p[1] && p[2]) {
        *cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) |
              (uint32_t)(p[2] & 0x3Fu);
        return 3;
    }
    *cp = '?';
    return 1;
}

static int draw_wrapped_utf8(uint8_t *fb, int x, int y, const char *s,
                             uint8_t px, int max_w, int line_h, int max_lines, int black)
{
    if (!s || max_lines <= 0) return 0;
    const uint8_t *p = (const uint8_t *)s;
    int lines_drawn = 0;
    char lbuf[96];
    while (*p && lines_drawn < max_lines) {
        int li = 0;
        int w = 0;
        while (*p) {
            if (*p == '\r') { p++; continue; }
            if (*p == '\n') { p++; break; }
            uint32_t cp = 0;
            int nb = utf8_step(p, &cp);
            int adv = mp_mix_char_adv(cp, px);
            if (w + adv > max_w && li > 0) break;
            if (li + nb >= (int)sizeof(lbuf) - 1) break;
            memcpy(lbuf + li, p, (size_t)nb);
            li += nb;
            w += adv;
            p += nb;
        }
        lbuf[li] = '\0';
        mp_utf8_draw_px(fb, x, y + lines_drawn * line_h, lbuf, px, max_w, black);
        lines_drawn++;
    }
    return lines_drawn;
}

/* ================================================================== *
 * 3. 状态初始化与查询
 * ================================================================== */
void mp_custom_init(void)
{
    memset(&mp_custom, 0, sizeof(mp_custom));
    mp_custom.music_volume = mp_settings.volume > 100u ? 100u : mp_settings.volume;
    mp_audio_set_volume(mp_custom.music_volume);
    mp_custom.lock_prev_screen = MP_SCREEN_HOME;
}

const char *mp_custom_clock_name(uint8_t style)
{
    return k_clock_names[style % MP_CLOCK_STYLE_COUNT];
}

const char *mp_custom_font_label(uint8_t px)
{
    if (px == 10u) return "微字 10px";
    if (px == 12u) return "小字 12px";
    return "中小 14px";
}

uint8_t mp_custom_vocab_book_count(void)
{
    return s_sd_vocab_cnt;
}

const char *mp_custom_vocab_current_word(void)
{
    if (mp_custom.vocab_queue_pos >= mp_custom.vocab_queue_len) return "";
    uint8_t wi = mp_custom.vocab_queue[mp_custom.vocab_queue_pos];
    return get_vocab_word(wi)->word;
}

uint8_t mp_custom_music_count(void)
{
    /* 只统计 /sdcard/music 下真实存在的 .wav/.ima 曲目 */
    return s_sd_music_cnt;
}

void mp_custom_music_play_idx_at(uint8_t idx, uint32_t start_ms)
{
    uint8_t total = mp_custom_music_count();
    if (total == 0) return;
    idx %= total;
    uint32_t total_ms = 0;
    (void)mp_audio_probe_duration(s_sd_music[idx].path, &total_ms);
    if (start_ms > total_ms) start_ms = total_ms;
    mp_custom.music_idx = idx;
    mp_custom.music_pos_ms = start_ms;
    mp_custom.music_total_ms = total_ms;
    (void)mp_audio_play_wav_at(s_sd_music[idx].path, true, start_ms);
}

void mp_custom_music_play_idx(uint8_t idx)
{
    mp_custom_music_play_idx_at(idx, 0);
}

bool mp_custom_music_delete_idx(uint8_t idx)
{
    uint8_t total = mp_custom_music_count();
    if (total == 0 || idx >= total) return false;
    if (mp_custom.music_playing && mp_custom.music_idx == idx) {
        mp_audio_stop();
        mp_custom.music_playing = 0;
    }
    if (remove(s_sd_music[idx].path) != 0) return false;
    mp_custom_rescan_media();
    total = mp_custom_music_count();
    if (mp_custom.music_sel >= total) mp_custom.music_sel = (total > 0u) ? (uint8_t)(total - 1u) : 0u;
    if (mp_custom.music_idx >= total) mp_custom.music_idx = 0u;
    return true;
}

bool mp_custom_vocab_delete_idx(uint8_t book_sel)
{
    /* 仅允许删除 /sdcard/vocab/ 下用户导入的词书，绝不删除原厂 /sdcard/bk/ 目录 */
    if (book_sel >= s_sd_vocab_cnt || s_sd_vocab[book_sel].is_stock_dir) return false;
    uint32_t key = vocab_path_key(s_sd_vocab[book_sel].path);
    if (remove(s_sd_vocab[book_sel].path) != 0) return false;
    mp_store_vocab_clear(key);
    mp_custom_rescan_media();
    uint8_t max_sel = mp_custom_vocab_book_count();
    if (mp_custom.vocab_book_sel > max_sel) mp_custom.vocab_book_sel = max_sel;
    return true;
}

/* FNV-1a 32 位：按词书路径生成进度键（写入 vocab.bin 时通过 CRC 校验）。 */
static uint32_t vocab_path_key(const char *path)
{
    uint32_t h = 2166136261u;
    if (!path) return h;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        h ^= (uint32_t)*p;
        h *= 16777619u;
    }
    return h;
}

bool mp_custom_vocab_start(uint8_t book_sel)
{
    mp_custom.vocab_queue_len = 0;
    mp_custom.vocab_cur_book = book_sel;
    if (book_sel >= s_sd_vocab_cnt) {
        /* 生词本占位：内置词书已移除，当前没有可复习的错词来源。 */
        return false;
    }
    /* SD 卡词书 / 原厂 bk0/bk1 词书（文件或目录） */
    uint8_t loaded = s_sd_vocab[book_sel].is_stock_dir
                         ? load_vocab_stock_path(s_sd_vocab[book_sel].path)
                         : load_vocab_txt(s_sd_vocab[book_sel].path);
    if (loaded == 0) return false;

    s_vocab_key = vocab_path_key(s_sd_vocab[book_sel].path);
    s_vocab_known = 0;
    s_vocab_wrong = 0;
    (void)mp_store_vocab_load(s_vocab_key, &s_vocab_known, &s_vocab_wrong);
    uint32_t limit = (loaded >= 32u) ? 0xFFFFFFFFu : ((1u << loaded) - 1u);
    s_vocab_known &= limit;
    s_vocab_wrong &= limit;
    if (s_vocab_known == limit) {
        /* 已全部掌握：重新开始一轮并清空记录。 */
        s_vocab_known = 0;
        s_vocab_wrong = 0;
        (void)mp_store_vocab_save(s_vocab_key, 0, 0);
    }
    for (uint8_t i = 0; i < loaded && mp_custom.vocab_queue_len < 32u; i++) {
        if ((s_vocab_known & (1u << i)) != 0u) continue;
        mp_custom.vocab_queue[mp_custom.vocab_queue_len++] = (uint8_t)(0x80u | i);
    }
    if (mp_custom.vocab_queue_len == 0) return false;
    mp_custom.vocab_queue_init = mp_custom.vocab_queue_len;
    mp_custom.vocab_queue_pos = 0;
    mp_custom.vocab_sub_page = 0;
    mp_custom.vocab_answered = 0;
    mp_custom.vocab_choice = 0;
    mp_custom.vocab_edited = 0;
    mp_custom.vocab_known_cnt = 0;
    mp_custom.vocab_wrong_cnt = 0;
    return true;
}

void mp_custom_vocab_commit_next(void)
{
    if (mp_custom.vocab_queue_pos >= mp_custom.vocab_queue_len) return;
    uint8_t gid = mp_custom.vocab_queue[mp_custom.vocab_queue_pos];
    uint8_t wi = (uint8_t)(gid & 0x7Fu);
    uint32_t bit = (wi < 32u) ? (1u << wi) : 0u;
    if (mp_custom.vocab_choice == 1u) {
        mp_custom.vocab_known_cnt++;
        s_vocab_known |= bit;
        s_vocab_wrong &= ~bit;
    } else {
        mp_custom.vocab_wrong_cnt++;
        s_vocab_wrong |= bit;
        s_vocab_known &= ~bit;
        if (mp_custom.vocab_queue_len < 30u &&
            mp_custom.vocab_queue_len < (uint8_t)(mp_custom.vocab_queue_init * 2u)) {
            mp_custom.vocab_queue[mp_custom.vocab_queue_len++] = gid;
        }
    }
    if (bit != 0u) {
        (void)mp_store_vocab_save(s_vocab_key, s_vocab_known, s_vocab_wrong);
    }
    mp_custom.vocab_queue_pos++;
    mp_custom.vocab_sub_page = 0;
    mp_custom.vocab_answered = 0;
    mp_custom.vocab_choice = 0;
    mp_custom.vocab_edited = 0;
}

/* ================================================================== *
 * 4. 四卡片主桌面【应用】【小说】【音乐】【设置】
 * ================================================================== */
static void draw_card_icon(uint8_t *fb, int kind, int cx, int y, int fg)
{
    if (kind == 0) {
        /* 应用：2×2 圆角小方块网格 */
        int x = cx - 12;
        rrect_frame(fb, x, y, 24, 21, fg);
        rrect_fill(fb, x + 4, y + 3, 6, 6, fg);
        rrect_fill(fb, x + 14, y + 3, 6, 6, fg);
        rrect_fill(fb, x + 4, y + 12, 6, 6, fg);
        rrect_fill(fb, x + 14, y + 12, 6, 6, fg);
    } else if (kind == 1) {
        int x = cx - 13;
        rrect_frame(fb, x, y + 1, 13, 19, fg);
        rrect_frame(fb, x + 12, y + 1, 13, 19, fg);
        gfx_hline(fb, x + 3, x + 9, y + 6, fg);
        gfx_hline(fb, x + 3, x + 9, y + 10, fg);
        gfx_hline(fb, x + 3, x + 9, y + 14, fg);
        gfx_hline(fb, x + 16, x + 22, y + 6, fg);
        gfx_hline(fb, x + 16, x + 22, y + 10, fg);
        gfx_hline(fb, x + 16, x + 22, y + 14, fg);
    } else if (kind == 2) {
        int x = cx - 11;
        gfx_rect(fb, x + 5, y + 1, 13, 3, fg);
        gfx_rect(fb, x + 5, y + 5, 13, 2, fg);
        gfx_rect(fb, x + 5, y + 1, 2, 15, fg);
        gfx_rect(fb, x + 16, y + 1, 2, 13, fg);
        rrect_fill(fb, x + 1, y + 14, 6, 5, fg);
        rrect_fill(fb, x + 12, y + 12, 6, 5, fg);
    } else {
        int x = cx - 12;
        gfx_hline(fb, x + 1, x + 22, y + 4, fg);
        rrect_fill(fb, x + 5, y + 2, 4, 5, fg);
        gfx_hline(fb, x + 1, x + 22, y + 10, fg);
        rrect_fill(fb, x + 14, y + 8, 4, 5, fg);
        gfx_hline(fb, x + 1, x + 22, y + 16, fg);
        rrect_fill(fb, x + 8, y + 14, 4, 5, fg);
    }
}

void mp_custom_render_home(uint8_t *fb, const mp_ui_state_t *st, uint16_t book_count)
{
    static const char *const k_wk[8] = {"", "周一", "周二", "周三", "周四", "周五", "周六", "周日"};
    char left[24];
    uint8_t wk = (st->week >= 1 && st->week <= 7) ? st->week : 1;
    snprintf(left, sizeof(left), "%u月%u日 %s",
             (unsigned)(st->month ? st->month : 1),
             (unsigned)(st->day ? st->day : 1), k_wk[wk]);
    draw_simple_status(fb, st, left, NULL, true);

    static const char *const k_titles[4] = { "应用", "小说", "音乐", "设置" };
    char subs[4][16] = {{0}};
    snprintf(subs[0], sizeof(subs[0]), "9应用");
    snprintf(subs[1], sizeof(subs[1]), "%u本书", (unsigned)book_count);
    if (mp_custom.music_playing) {
        snprintf(subs[2], sizeof(subs[2]), "播放中");
    } else {
        snprintf(subs[2], sizeof(subs[2]), "%u首歌", (unsigned)mp_custom_music_count());
    }
    /* 设置卡片不再显示壁纸槽号（subs[3] 保持空串，绘制时跳过）。 */

    const int pos[4] = { 7, 67, 127, 187 };
    for (int i = 0; i < 4; i++) {
        int x = pos[i];
        bool sel = (mp_custom.home_sel == (uint8_t)i);
        if (sel) {
            rrect_fill(fb, x, 24, 56, 74, 1);
        } else {
            rrect_frame(fb, x, 24, 56, 74, 1);
            rrect_frame(fb, x + 1, 25, 54, 72, 1);
        }
        int fg = sel ? 0 : 1;
        draw_card_icon(fb, i, x + 28, 32, fg);
        int tw = mp_utf8_width_px(k_titles[i], 16);
        mp_utf8_draw_px(fb, x + (56 - tw) / 2, 59, k_titles[i], 16, 56, fg);
        if (subs[i][0] != '\0') {
            int sw = mp_utf8_width_px(subs[i], 10);
            mp_utf8_draw_px(fb, x + (56 - sw) / 2, 80, subs[i], 10, 56, fg);
        }
    }

    draw_bottom_hint_str(fb, "[◀▶]选卡片   [○]进入   长按[▶]锁屏");
}

/* ================================================================== *
 * 5. 背单词页面（双胶囊模式栏 + 看中想英强反白顶栏 + 例句翻页 + 改判）
 * ================================================================== */
void mp_custom_render_vocab_books(uint8_t *fb, const mp_ui_state_t *st)
{
    draw_simple_status(fb, st, "背单词 · 词书", "", true);

    bool is_cn = (mp_settings.vocab_mode == MP_VOCAB_MODE_CN2EN);
    if (!is_cn) rrect_fill(fb, 6, 20, 116, 17, 1);
    else rrect_frame(fb, 6, 20, 116, 17, 1);
    mp_utf8_draw_px(fb, 12, 23, !is_cn ? "● 看英想中(当前)" : "  看英想中", 12, 108, !is_cn ? 0 : 1);

    if (is_cn) rrect_fill(fb, 128, 20, 116, 17, 1);
    else rrect_frame(fb, 128, 20, 116, 17, 1);
    mp_utf8_draw_px(fb, 134, 23, is_cn ? "● 看中想英(当前)" : "  看中想英", 12, 108, is_cn ? 0 : 1);

    int total = (int)mp_custom_vocab_book_count() + 1;
    int vis = 3;
    int scroll = 0;
    if (total > vis) {
        scroll = (int)mp_custom.vocab_book_sel - 1;
        if (scroll < 0) scroll = 0;
        if (scroll > total - vis) scroll = total - vis;
    }
    int bar_w = 232;
    for (int i = 0; i < vis && (scroll + i) < total; i++) {
        int idx = scroll + i;
        int top = 40 + i * 20;
        bool sel = (idx == (int)mp_custom.vocab_book_sel);
        int fg = sel ? 0 : 1;
        if (sel) rrect_fill(fb, 6, top, bar_w, 19, 1);

        const char *name;
        char rbuf[20];
        if (idx < (int)s_sd_vocab_cnt) {
            name = s_sd_vocab[idx].name;
            snprintf(rbuf, sizeof(rbuf), "%s", s_sd_vocab[idx].is_stock_dir ? "原厂" : "SD");
        } else {
            name = "★ 生词本 (错词复习)";
            snprintf(rbuf, sizeof(rbuf), "%s", "0词");
        }
        mp_utf8_draw_px(fb, 12, top + 2, name, 14, bar_w - 58, fg);
        int rw = mp_utf8_width_px(rbuf, 12);
        mp_utf8_draw_px(fb, 6 + bar_w - rw - 6, top + 4, rbuf, 12, rw + 2, fg);
    }
    if (total > vis) {
        for (int y = 41; y <= 98; y += 3) gfx_px(fb, 243, y, 1);
        int kh = (58 * vis) / total;
        if (kh < 12) kh = 12;
        int ky = 41 + ((58 - kh) * scroll) / (total - vis);
        gfx_rect(fb, 243, ky, 2, kh, 1);
    }

    draw_bottom_hint_str(fb, "[◀▶]选书 长按[◀]切模式 [○]背词 [×]返回");
}

static void mask_word_in_sentence(const char *src, const char *word, char *dst, size_t cap)
{
    size_t wlen = strlen(word);
    size_t di = 0;
    const char *p = src;
    while (*p && di + 8 < cap) {
        bool match = (wlen > 0);
        for (size_t k = 0; k < wlen && match; k++) {
            if (tolower((unsigned char)p[k]) != tolower((unsigned char)word[k])) match = false;
        }
        if (match) {
            memcpy(dst + di, "______", 6);
            di += 6;
            p += wlen;
        } else {
            dst[di++] = *p++;
        }
    }
    dst[di] = '\0';
}

void mp_custom_render_vocab_study(uint8_t *fb, const mp_ui_state_t *st)
{
    if (mp_custom.vocab_queue_pos >= mp_custom.vocab_queue_len) {
        mp_custom_render_vocab_summary(fb, st);
        return;
    }
    uint8_t gid = mp_custom.vocab_queue[mp_custom.vocab_queue_pos];
    const mp_vocab_word_t *w = get_vocab_word(gid);
    bool is_cn = (mp_settings.vocab_mode == MP_VOCAB_MODE_CN2EN);
    const char *bname;
    if (mp_custom.vocab_cur_book < s_sd_vocab_cnt) {
        bname = s_sd_vocab[mp_custom.vocab_cur_book].name;
    } else {
        bname = "生词本";
    }
    char prog[24];
    if (mp_custom.vocab_queue_pos >= mp_custom.vocab_queue_init) {
        snprintf(prog, sizeof(prog), "重考 %u/%u",
                 (unsigned)(mp_custom.vocab_queue_pos - mp_custom.vocab_queue_init + 1u),
                 (unsigned)(mp_custom.vocab_queue_len - mp_custom.vocab_queue_init));
    } else {
        snprintf(prog, sizeof(prog), "%u/%u",
                 (unsigned)(mp_custom.vocab_queue_pos + 1u),
                 (unsigned)mp_custom.vocab_queue_init);
    }

    if (is_cn) {
        gfx_rect(fb, 0, 0, MP_FB_W, 18, 1);
        mp_utf8_draw_px(fb, 6, 3, "★ 看中想英", 12, 82, 0);
        char mid[32];
        snprintf(mid, sizeof(mid), "%s", prog);
        int mw = mp_utf8_width_px(mid, 12);
        mp_utf8_draw_px(fb, (MP_FB_W - mw) / 2 + 8, 3, mid, 12, 100, 0);
        char bat[12];
        snprintf(bat, sizeof(bat), "%u%%", (unsigned)st->battery);
        mp_utf8_draw_px(fb, 214, 3, bat, 12, 34, 0);
    } else {
        char lhdr[32];
        snprintf(lhdr, sizeof(lhdr), "英→中·%.12s", bname);
        draw_simple_status(fb, st, lhdr, prog, true);
    }

    uint8_t pg = mp_custom.vocab_sub_page % 3u;
    char pgl[12];
    snprintf(pgl, sizeof(pgl), "< %u/3 >", (unsigned)(pg + 1u));
    int pgw = mp_utf8_width_px(pgl, 10);
    mp_utf8_draw_px(fb, MP_FB_W - pgw - 6, 22, pgl, 10, pgw + 2, 1);

    if (pg == 0u) {
        if (!mp_custom.vocab_answered) {
            if (!is_cn) {
                uint8_t wpx = 24;
                if (mp_utf8_width_px(w->word, 24) > 205) wpx = 20;
                if (mp_utf8_width_px(w->word, wpx) > 205) wpx = 16;
                mp_utf8_draw_center_px(fb, 30, w->word, wpx, 1);
                mp_utf8_draw_center_px(fb, 60, w->phon, 12, 1);
                dotted_hline(fb, 18, 231, 79);
                mp_utf8_draw_center_px(fb, 85, "点 [○]认识/[×]不认识 看中文 · [◀▶]翻例句", 10, 1);
            } else {
                rrect_fill(fb, 8, 22, 54, 14, 1);
                mp_utf8_draw_px(fb, 12, 24, "想出英文", 10, 48, 0);
                draw_wrapped_utf8(fb, 10, 40, w->mean, 14, 230, 17, 2, 1);
                char blanks[48];
                size_t wl = strlen(w->word);
                if (wl > 12) wl = 12;
                size_t bi = 0;
                blanks[bi++] = '['; blanks[bi++] = ' ';
                for (size_t k = 0; k < wl; k++) { blanks[bi++] = '_'; blanks[bi++] = ' '; }
                snprintf(blanks + bi, sizeof(blanks) - bi, "] (%u字母)", (unsigned)strlen(w->word));
                mp_utf8_draw_center_px(fb, 78, blanks, 10, 1);
                mp_utf8_draw_center_px(fb, 91, "点 [○]认识/[×]不认识 揭晓英文", 10, 1);
            }
        } else {
            uint8_t wpx = (mp_utf8_width_px(w->word, 20) > 190) ? 16 : 20;
            mp_utf8_draw_px(fb, 8, 22, w->word, wpx, 195, 1);
            mp_utf8_draw_px(fb, 8, 45, w->phon, 10, 230, 1);
            draw_wrapped_utf8(fb, 8, 59, w->mean, 12, 234, 13, 2, 1);

            const char *badge;
            if (mp_custom.vocab_edited == 1u) badge = "已改为:[○]认识  短按○进入下一词";
            else if (mp_custom.vocab_edited == 2u) badge = "已改为:[×]不认识  短按○进入下一词";
            else if (mp_custom.vocab_choice == 1u) badge = "已标:[○]认识  长按×改不认识  短按○继续";
            else badge = "已标:[×]不认识  长按○改认识  短按○继续";
            rrect_fill(fb, 6, 86, 238, 15, 1);
            mp_utf8_draw_px(fb, 11, 88, badge, 10, 228, 0);
        }
    } else {
        const char *en = (pg == 1u) ? w->ex1_en : w->ex2_en;
        const char *cn = (pg == 1u) ? w->ex1_cn : w->ex2_cn;
        char hdr[40];
        if (is_cn && !mp_custom.vocab_answered) {
            snprintf(hdr, sizeof(hdr), "例句 %u (中→英 挖空)", (unsigned)pg);
        } else {
            snprintf(hdr, sizeof(hdr), "%s · 例句 %u", w->word, (unsigned)pg);
        }
        mp_utf8_draw_px(fb, 8, 22, hdr, 12, 185, 1);
        gfx_hline(fb, 8, 241, 37, 1);
        if (is_cn && !mp_custom.vocab_answered) {
            char masked[96];
            mask_word_in_sentence(en, w->word, masked, sizeof(masked));
            draw_wrapped_utf8(fb, 8, 42, masked, 12, 234, 14, 2, 1);
        } else {
            draw_wrapped_utf8(fb, 8, 42, en, 12, 234, 14, 2, 1);
        }
        draw_wrapped_utf8(fb, 8, 74, cn, 10, 234, 12, 2, 1);
    }

    if (!mp_custom.vocab_answered) {
        draw_bottom_hint_str(fb, "[◀▶]例句  [○]认识  [×]不认识");
    } else {
        draw_bottom_hint_str(fb, "[◀▶]例句  [○]下一词  长按[◀]退出");
    }
}

void mp_custom_render_vocab_summary(uint8_t *fb, const mp_ui_state_t *st)
{
    draw_simple_status(fb, st, "本组学习完成", "", true);
    mp_utf8_draw_center_px(fb, 26, "本组单词背诵完成!", 16, 1);
    uint16_t tot = mp_custom.vocab_known_cnt + mp_custom.vocab_wrong_cnt;
    if (tot == 0) tot = 1;
    uint16_t acc = (uint16_t)((mp_custom.vocab_known_cnt * 100u) / tot);
    rrect_frame(fb, 16, 48, 218, 46, 1);
    char s1[48], s2[40];
    snprintf(s1, sizeof(s1), "认识 %u · 生词 %u · 掌握 %u%%",
             (unsigned)mp_custom.vocab_known_cnt,
             (unsigned)mp_custom.vocab_wrong_cnt, (unsigned)acc);
    snprintf(s2, sizeof(s2), "本轮错词 %u 词", (unsigned)mp_custom.vocab_wrong_cnt);
    mp_utf8_draw_center_px(fb, 55, s1, 10, 1);
    mp_utf8_draw_center_px(fb, 74, s2, 12, 1);
    draw_bottom_hint_str(fb, "[○]再学一组   [×]返回词书列表");
}

/* ================================================================== *
 * 6. 省电【音乐】播放器（进度条每 5 秒局刷）
 * ================================================================== */
static void draw_static_vinyl(uint8_t *fb, int cx, int cy, int r, bool playing)
{
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 <= r * r && d2 >= (r - 2) * (r - 2)) gfx_px(fb, cx + dx, cy + dy, 1);
            else if (d2 <= r * r && d2 >= 81) {
                if (((d2 / 14) % 2) == 0) gfx_px(fb, cx + dx, cy + dy, 1);
            } else if (d2 < 81) {
                gfx_px(fb, cx + dx, cy + dy, 0);
            }
        }
    }
    if (playing) {
        for (int col = 0; col < 7; col++) {
            int hh = 4 - (col * 4) / 6;
            if (hh < 0) hh = 0;
            gfx_vline(fb, cx - 2 + col, cy - hh, cy + hh, 1);
        }
    } else {
        gfx_rect(fb, cx - 4, cy - 4, 3, 9, 1);
        gfx_rect(fb, cx + 2, cy - 4, 3, 9, 1);
    }
}

void mp_custom_render_music_list(uint8_t *fb, const mp_ui_state_t *st)
{
    int total = (int)mp_custom_music_count();
    char cnt_str[16];
    snprintf(cnt_str, sizeof(cnt_str), "共%d首", total);
    draw_simple_status(fb, st, "音乐曲库", cnt_str, true);
    int vis = 3;
    int scroll = 0;
    if (total > vis) {
        scroll = (int)mp_custom.music_sel - 1;
        if (scroll < 0) scroll = 0;
        if (scroll > total - vis) scroll = total - vis;
    }
    int bar_w = (total > vis) ? 232 : 238;
    for (int i = 0; i < vis && (scroll + i) < total; i++) {
        int idx = scroll + i;
        int top = 21 + i * 24;
        bool sel = (mp_custom.music_sel == (uint8_t)idx);
        int fg = sel ? 0 : 1;
        if (sel) rrect_fill(fb, 6, top, bar_w, 21, 1);
        const char *title = s_sd_music[idx].title;
        const char *tag   = "SD";
        char line[52];
        snprintf(line, sizeof(line), "%s%s",
                 (mp_custom.music_playing && mp_custom.music_idx == (uint8_t)idx) ? "♪ " : "",
                 title);
        mp_utf8_draw_px(fb, 12, top + 3, line, 14, bar_w - 52, fg);
        int rw = mp_utf8_width_px(tag, 12);
        mp_utf8_draw_px(fb, 6 + bar_w - rw - 6, top + 5, tag, 12, rw + 2, fg);
    }
    if (total > vis) {
        for (int y = 22; y <= 94; y += 3) gfx_px(fb, 243, y, 1);
        int kh = (72 * vis) / total;
        if (kh < 12) kh = 12;
        int ky = 22 + ((72 - kh) * scroll) / (total - vis);
        gfx_rect(fb, 243, ky, 2, kh, 1);
    }
    if (total == 0) {
        mp_utf8_draw_center_px(fb, 52, "曲库为空，用手机 App 上传音乐", 12, 1);
    }
    draw_bottom_hint_str(fb, (total > 0)
                                 ? "[◀▶]选歌 [○]播 [长×]删 [▭]主页"
                                 : "[×]回主桌面");
}

void mp_custom_render_music_play(uint8_t *fb, const mp_ui_state_t *st)
{
    uint8_t total = mp_custom_music_count();
    if (total == 0) {
        draw_simple_status(fb, st, "音乐播放", "0/0", true);
        mp_utf8_draw_center_px(fb, 52, "曲库为空", 14, 1);
        draw_bottom_hint_str(fb, "[▭]返回曲库");
        return;
    }
    uint8_t idx = (uint8_t)(mp_custom.music_idx % total);
    const char *title  = s_sd_music[idx].title;
    const char *artist = "本地音乐";
    const char *dur    = has_ext_ci(s_sd_music[idx].path, ".ima") ? "IMA" : "WAV";
    char mid[28];
    snprintf(mid, sizeof(mid), "%u/%u %s",
             (unsigned)(idx + 1u),
             (unsigned)total,
             k_music_modes[mp_custom.music_mode % 3u]);
    draw_simple_status(fb, st, "音乐播放", mid, true);

    draw_static_vinyl(fb, 33, 54, 22, mp_custom.music_playing != 0);

    mp_utf8_draw_px(fb, 64, 26, title, 16, 180, 1);
    char meta[48];
    snprintf(meta, sizeof(meta), "%s · %s", artist, dur);
    mp_utf8_draw_px(fb, 64, 46, meta, 10, 180, 1);

    draw_seg_bar(fb, 64, 62, 176, 11, st->music_pos_pct);

    dotted_hline(fb, 64, 240, 79);
    mp_utf8_draw_px(fb, 64, 85,
                    mp_custom.music_playing ? "状态: 播放中 (静显省电)" : "状态: 已暂停",
                    10, 180, 1);

    draw_bottom_hint_str(fb, "[◀]−3s [▶]+5s [○]停/播 [×]下首 [▭]曲库");
}

/* ================================================================== *
 * 7. 10 槽壁纸与 5 款高颜值锁屏时钟表盘
 * ================================================================== */
static void draw_wp_placeholder(uint8_t *fb, uint8_t slot)
{
    gfx_frame(fb, 20, 28, 210, 62, 1);
    gfx_frame(fb, 22, 30, 206, 58, 1);
    char info[24];
    snprintf(info, sizeof(info), "空槽 %u", (unsigned)(slot % MP_WP_SLOT_COUNT) + 1u);
    mp_utf8_draw_center_px(fb, 46, info, 16, 1);
    mp_utf8_draw_center_px(fb, 70, "可上传自定义壁纸", 10, 1);
}

static void draw_wp_4000(uint8_t *fb, const uint8_t *img, bool valid, uint8_t slot)
{
    if (valid && img) {
        for (int y = 0; y < MP_FB_H; y++) {
            int sy = y + 6;
            int band = (sy >> 3) * MP_FB_W;
            uint8_t mask = (uint8_t)(1u << (sy & 7));
            for (int x = 0; x < MP_FB_W; x++) {
                if (img[band + x] & mask) {
                    gfx_px(fb, x, y, 1);
                }
            }
        }
    } else {
        draw_wp_placeholder(fb, slot);
    }
}

void mp_custom_render_wp_setting(uint8_t *fb, const mp_ui_state_t *st,
                                 const uint8_t *slot_img, bool slot_valid)
{
    (void)st;
    uint8_t slot = mp_custom.wp_preview_slot % MP_WP_SLOT_COUNT;
    draw_wp_4000(fb, slot_img, slot_valid, slot);

    rrect_fill(fb, 6, 98, 238, 21, 0);
    rrect_frame(fb, 6, 98, 238, 21, 1);
    bool active = (mp_settings.active_wp_slot == slot);
    char info[64];
    snprintf(info, sizeof(info), "壁纸%u/10:%s%s ◀▶换 ○启用",
             (unsigned)(slot + 1u),
             slot_valid ? "自定义图" : "空槽",
             active ? "[当前]" : "");
    mp_utf8_draw_px(fb, 10, 103, info, 12, 230, 1);
}

static const char *shichen_name(uint8_t hh)
{
    static const char *const k_sc[12] = {
        "子时", "丑时", "寅时", "卯时", "辰时", "巳时",
        "午时", "未时", "申时", "酉时", "戌时", "亥时"
    };
    return k_sc[((hh + 1u) % 24u) / 2u];
}

static void render_clock_face(uint8_t *fb, const mp_ui_state_t *st,
                              uint8_t style, bool is_preview,
                              const uint8_t *wp_img, bool wp_valid)
{
    static const char *const k_wk_full[8] = {"", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日"};
    static const char *const k_wk_s[8] = {"", "周一", "周二", "周三", "周四", "周五", "周六", "周日"};
    static const char *const k_wk_en[8] = {"", "MON", "TUE", "WED", "THU", "FRI", "SAT", "SUN"};
    static const char *const k_mon_cn[13] = {
        "", "一月", "二月", "三月", "四月", "五月", "六月",
        "七月", "八月", "九月", "十月", "十一月", "十二月"
    };
    uint16_t yy = st->year ? st->year : 2026;
    uint8_t mo = (st->month >= 1 && st->month <= 12) ? st->month : 1;
    uint8_t dy = (st->day >= 1 && st->day <= 31) ? st->day : 1;
    uint8_t wk = (st->week >= 1 && st->week <= 7) ? st->week : 1;
    uint8_t hh = st->hour % 24u;
    uint8_t mi = st->min % 60u;

    char tstr[8], dstr[16];
    snprintf(tstr, sizeof(tstr), "%02u:%02u", (unsigned)hh, (unsigned)mi);
    snprintf(dstr, sizeof(dstr), "%04u-%02u-%02u", (unsigned)yy, (unsigned)mo, (unsigned)dy);

    style %= MP_CLOCK_STYLE_COUNT;
    if (style == 0u) {
        /* 样式 1：极简大字 */
        draw_simple_status(fb, st, dstr, k_wk_full[wk], false);
        int tw = mp_gfx_width(&Inter_Clock_66, tstr);
        int tx = (MP_FB_W - tw) / 2;
        if (tx < 4) tx = 4;
        mp_gfx_text(fb, &Inter_Clock_66, tx, 84, tstr);
        if (!is_preview) {
            draw_bottom_hint_str(fb, "[▭]锁屏  [◀]换表盘  长按[▶]解锁");
        }
    } else if (style == 1u) {
        /* 样式 2：壁纸悬浮卡 (保留底层壁纸) */
        draw_wp_4000(fb, wp_img, wp_valid, mp_settings.active_wp_slot);
        const int cx = 104, cy = 12, cw = 136, ch = 84;
        rrect_fill(fb, cx + 3, cy + 3, cw, ch, 1);
        rrect_fill(fb, cx, cy, cw, ch, 0);
        rrect_frame(fb, cx, cy, cw, ch, 1);
        rrect_frame(fb, cx + 1, cy + 1, cw - 2, ch - 2, 1);
        rrect_fill(fb, cx + 4, cy + 4, cw - 8, 16, 1);
        char hd[24], bp[12];
        snprintf(hd, sizeof(hd), "%02u/%02u %s", (unsigned)mo, (unsigned)dy, k_wk_s[wk]);
        snprintf(bp, sizeof(bp), "%u%%", (unsigned)st->battery);
        mp_utf8_draw_px(fb, cx + 9, cy + 6, hd, 12, 86, 0);
        mp_utf8_draw_px(fb, cx + cw - 34, cy + 7, bp, 10, 30, 0);
        int tw = mp_gfx_width(&Inter_Num_26, tstr);
        mp_gfx_text(fb, &Inter_Num_26, cx + (cw - tw) / 2, cy + 54, tstr);
        dotted_hline(fb, cx + 8, cx + cw - 9, cy + 63);
        mp_utf8_draw_px(fb, cx + 12, cy + 68, is_preview ? "壁纸透出悬浮样式" : "◀换表盘  ▭锁屏", 10, 118, 1);
    } else if (style == 2u) {
        /* 样式 3：复古电子表 (Casio 7-Seg) */
        rrect_frame(fb, 4, 3, 242, 116, 1);
        rrect_frame(fb, 6, 5, 238, 112, 1);
        rrect_fill(fb, 10, 8, 230, 13, 1);
        mp_utf8_draw_px(fb, 15, 10, "PAPERANG · QUARTZ", 10, 128, 0);
        mp_utf8_draw_px(fb, 154, 10, "24H", 10, 26, 0);
        char bat[16];
        snprintf(bat, sizeof(bat), "BAT:%u%%", (unsigned)st->battery);
        mp_utf8_draw_px(fb, 188, 10, bat, 10, 50, 0);

        static const char *const k_wks[7] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
        for (int i = 0; i < 7; i++) {
            int wx = 15 + i * 32;
            bool today = ((int)wk == i + 1);
            if (today) rrect_fill(fb, wx - 2, 24, 24, 12, 1);
            mp_utf8_draw_px(fb, wx + 3, 26, k_wks[i], 10, 20, today ? 0 : 1);
        }
        gfx_hline(fb, 10, 239, 38, 1);
        draw_seg7_pair(fb, 16, 44, 24, 48, 5, 6, hh, 1);
        rrect_fill(fb, 76, 55, 5, 5, 1);
        rrect_fill(fb, 76, 76, 5, 5, 1);
        draw_seg7_pair(fb, 87, 44, 24, 48, 5, 6, mi, 1);
        dotted_hline(fb, 150, 234, 62);
        char md[20];
        snprintf(md, sizeof(md), "%02u-%02u %s", (unsigned)mo, (unsigned)dy, k_wk_en[wk]);
        mp_utf8_draw_px(fb, 154, 47, md, 10, 82, 1);
        mp_utf8_draw_px(fb, 156, 70, "E-INK LCD", 10, 78, 1);
        if (!is_preview) {
            mp_utf8_draw_px(fb, 15, 101, "[◀]MODE  [▭]LOCK  [HOLD▶]UNLOCK", 10, 224, 1);
        }
    } else if (style == 3u) {
        /* 样式 4：国风书斋历 */
        rrect_frame(fb, 4, 3, 242, 116, 1);
        rrect_frame(fb, 7, 6, 236, 110, 1);
        const int px = 13, py = 11, pw = 86, ph = 98;
        rrect_frame(fb, px, py, pw, ph, 1);
        rrect_fill(fb, px, py, pw, 19, 1);
        gfx_rect(fb, px + 16, py + 4, 4, 4, 0);
        gfx_rect(fb, px + pw - 20, py + 4, 4, 4, 0);
        char mt[24];
        snprintf(mt, sizeof(mt), "%s·%s", k_mon_cn[mo], k_wk_s[wk]);
        int mtw = mp_utf8_width_px(mt, 12);
        mp_utf8_draw_px(fb, px + (pw - mtw) / 2, py + 4, mt, 12, pw - 4, 0);
        char dds[4];
        snprintf(dds, sizeof(dds), "%02u", (unsigned)dy);
        int dw = mp_gfx_width(&Inter_Clock_66, dds);
        mp_gfx_text(fb, &Inter_Clock_66, px + (pw - dw) / 2, py + 74, dds);
        dotted_hline(fb, px + 6, px + pw - 7, py + 80);
        mp_utf8_draw_px(fb, px + 14, py + 84, "宜 · 静心阅读", 10, 70, 1);

        const int rx = 108;
        rrect_fill(fb, rx, 13, 34, 17, 1);
        mp_utf8_draw_px(fb, rx + 5, 15, shichen_name(hh), 12, 30, 0);
        char ystr[16];
        snprintf(ystr, sizeof(ystr), "%04u年", (unsigned)yy);
        mp_utf8_draw_px(fb, rx + 40, 16, ystr, 12, 50, 1);
        mp_ui_battery(fb, 208, 15, st->battery, st->battery_valid, st->charging);
        mp_gfx_text(fb, &Inter_Num_26, rx + 8, 63, tstr);
        gfx_hline(fb, rx, 234, 71, 1);
        mp_utf8_draw_px(fb, rx + 2, 76, "书山有路 · 开卷有益", 12, 130, 1);
        if (!is_preview) {
            mp_utf8_draw_px(fb, rx + 2, 95, "◀换样式 ▭锁屏 长按▶解锁", 10, 132, 1);
        }
    } else {
        /* 样式 5：极客仪表盘 */
        gfx_rect(fb, 0, 0, MP_FB_W, 15, 1);
        mp_utf8_draw_px(fb, 6, 3, "E2.CHRONO // SYS_HUD", 10, 160, 0);
        char bat[16];
        snprintf(bat, sizeof(bat), "BAT:%u%%", (unsigned)st->battery);
        mp_utf8_draw_px(fb, 190, 3, bat, 10, 56, 0);

        const int bx = 7, by = 21, bw = 138, bh = 76;
        rrect_frame(fb, bx, by, bw, bh, 1);
        char loc[32];
        snprintf(loc, sizeof(loc), "%04u.%02u.%02u %s", (unsigned)yy, (unsigned)mo, (unsigned)dy, k_wk_en[wk]);
        mp_utf8_draw_px(fb, bx + 7, by + 4, loc, 10, 126, 1);
        gfx_hline(fb, bx + 5, bx + bw - 6, by + 16, 1);
        draw_seg7_pair(fb, bx + 12, by + 22, 20, 36, 4, 4, hh, 1);
        rrect_fill(fb, bx + 64, by + 31, 4, 4, 1);
        rrect_fill(fb, bx + 64, by + 45, 4, 4, 1);
        draw_seg7_pair(fb, bx + 74, by + 22, 20, 36, 4, 4, mi, 1);
        char fmeta[32];
        snprintf(fmeta, sizeof(fmeta), "FONT:%uPX WP:%u/10",
                 (unsigned)mp_settings.read_font_px, (unsigned)(mp_settings.active_wp_slot + 1u));
        mp_utf8_draw_px(fb, bx + 7, by + 63, fmeta, 10, 126, 1);

        int day_pct = (int)(((uint32_t)(hh * 60u + mi) * 100u) / 1440u);
        char g1[20], g2[20], g3[20];
        snprintf(g1, sizeof(g1), "DAY  %d%%", day_pct);
        snprintf(g2, sizeof(g2), "PWR  %u%%", (unsigned)st->battery);
        snprintf(g3, sizeof(g3), "READ %u%%", (unsigned)st->percent);
        mp_utf8_draw_px(fb, 152, 21, g1, 10, 91, 1);
        draw_seg_bar(fb, 152, 33, 91, 10, day_pct);
        mp_utf8_draw_px(fb, 152, 47, g2, 10, 91, 1);
        draw_seg_bar(fb, 152, 59, 91, 10, st->battery);
        mp_utf8_draw_px(fb, 152, 73, g3, 10, 91, 1);
        draw_seg_bar(fb, 152, 85, 91, 10, st->percent);

        if (!is_preview) {
            gfx_hline(fb, 0, MP_FB_W - 1, 102, 1);
            mp_utf8_draw_px(fb, 10, 106, "[◀]STYLE  [▭]LOCK  [HOLD▶]UNLOCK", 10, 232, 1);
        }
    }
}

void mp_custom_render_clock_setting(uint8_t *fb, const mp_ui_state_t *st,
                                    const uint8_t *wp_img, bool wp_valid)
{
    uint8_t s = mp_custom.clock_preview_style % MP_CLOCK_STYLE_COUNT;
    render_clock_face(fb, st, s, true, wp_img, wp_valid);
    rrect_fill(fb, 4, 99, 242, 21, 0);
    rrect_frame(fb, 4, 99, 242, 21, 1);
    char info[64];
    snprintf(info, sizeof(info), "样式%u/%u:%s%s ◀▶换 ○应用",
             (unsigned)(s + 1u), (unsigned)MP_CLOCK_STYLE_COUNT,
             k_clock_names[s], (mp_settings.clock_style == s) ? "[当前]" : "");
    mp_utf8_draw_px(fb, 9, 104, info, 12, 232, 1);
}

void mp_custom_render_lock(uint8_t *fb, const mp_ui_state_t *st,
                           const uint8_t *wp_img, bool wp_valid)
{
    if (mp_settings.clock_mode || mp_custom.lock_show_time) {
        render_clock_face(fb, st, mp_settings.clock_style, false, wp_img, wp_valid);
        return;
    }
    draw_wp_4000(fb, wp_img, wp_valid, mp_settings.active_wp_slot);
}

/* ================================================================== *
 * 8. 安全只读探测：获取原厂槽信息 / 只读分片 / /sdcard/bk 目录列表
 *    （绝不写入 Flash、绝不碰 NVS/Bootloader/phy_init）
 * ================================================================== */
int mp_custom_ble_probe(uint8_t op, const uint8_t *data, uint8_t len,
                        uint8_t *resp, uint16_t resp_cap, uint16_t *resp_len)
{
    if (!resp || !resp_len || resp_cap < 8) return -1;
    *resp_len = 0;

#ifdef ESP_PLATFORM
    if (op == 0x60u) {
        /* 返回另一原厂 OTA 分区只读元数据：[0x60][0x00][addr u32 BE][size u32 BE][proj 16B] */
        const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
        if (!other || resp_cap < 26u) {
            resp[0] = op; resp[1] = 0xFF; *resp_len = 2;
            return 0;
        }
        esp_app_desc_t desc;
        memset(&desc, 0, sizeof(desc));
        (void)esp_ota_get_partition_description(other, &desc);
        resp[0] = op;
        resp[1] = 0x00;
        resp[2] = (uint8_t)(other->address >> 24);
        resp[3] = (uint8_t)(other->address >> 16);
        resp[4] = (uint8_t)(other->address >> 8);
        resp[5] = (uint8_t)(other->address);
        resp[6] = (uint8_t)(other->size >> 24);
        resp[7] = (uint8_t)(other->size >> 16);
        resp[8] = (uint8_t)(other->size >> 8);
        resp[9] = (uint8_t)(other->size);
        memcpy(resp + 10, desc.project_name, 16);
        *resp_len = 26;
        return 0;
    }
    if (op == 0x61u) {
        /* 仅允许只读另一原厂 OTA 分区边界内数据：[off u32 BE][req_len u8 <= 200] */
        if (len < 5u) { resp[0] = op; resp[1] = 0xFD; *resp_len = 2; return 0; }
        uint32_t off = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                       ((uint32_t)data[2] << 8) | (uint32_t)data[3];
        uint8_t rlen = data[4];
        if (rlen > 200u) rlen = 200u;
        const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
        if (!other || off >= other->size || rlen == 0u ||
            (uint32_t)rlen > other->size - off || (uint16_t)(rlen + 2u) > resp_cap) {
            resp[0] = op; resp[1] = 0xFD; *resp_len = 2;
            return 0;
        }
        if (esp_partition_read(other, off, resp + 2, rlen) != ESP_OK) {
            resp[0] = op; resp[1] = 0xFF; *resp_len = 2;
            return 0;
        }
        resp[0] = op;
        resp[1] = 0x00;
        *resp_len = (uint16_t)(2u + rlen);
        return 0;
    }
    if (op == 0x63u) {
        /* 高速突发只读原厂分区：[off u32 BE][burst_len u16 BE (<= 8192)]
         * 返回多包 [0x63][rel_off u16 BE][data <= 200B]，最后发 [0x63][0xFF][0xFF] 表示本段结束 */
        if (len < 6u) { resp[0] = op; resp[1] = 0xFD; *resp_len = 2; return 0; }
        uint32_t off = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                       ((uint32_t)data[2] << 8) | (uint32_t)data[3];
        uint16_t blen = (uint16_t)(((uint16_t)data[4] << 8) | (uint16_t)data[5]);
        if (blen > 8192u) blen = 8192u;
        const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
        if (!other || off >= other->size || blen == 0u || (uint32_t)blen > other->size - off) {
            resp[0] = op; resp[1] = 0xFD; *resp_len = 2;
            return 0;
        }
        mp_ble_set_upload_active(1);
        uint16_t sent = 0;
        uint8_t pkt[204];
        while (sent < blen) {
            uint16_t take = (uint16_t)(blen - sent);
            if (take > 200u) take = 200u;
            if (esp_partition_read(other, off + sent, pkt + 3, take) != ESP_OK) {
                resp[0] = op; resp[1] = 0xFF; *resp_len = 2;
                return 0;
            }
            pkt[0] = 0x63u;
            pkt[1] = (uint8_t)(sent >> 8);
            pkt[2] = (uint8_t)(sent & 0xFFu);
            if (mp_ble_notify(pkt, (uint16_t)(3u + take)) != 0) {
                vTaskDelay(pdMS_TO_TICKS(15));
                (void)mp_ble_notify(pkt, (uint16_t)(3u + take));
            }
            sent = (uint16_t)(sent + take);
            vTaskDelay(pdMS_TO_TICKS(6));
        }
        resp[0] = 0x63u;
        resp[1] = 0xFFu;
        resp[2] = 0xFFu;
        *resp_len = 3;
        return 0;
    }
#endif
    if (op == 0x62u) {
        /* 只读列出 /sdcard/bk 文件名清单（以 '\n' 分隔，最多 200 B） */
        DIR *d = opendir("/sdcard/bk");
        resp[0] = op;
        if (!d) {
            resp[1] = 0xFF;
            *resp_len = 2;
            return 0;
        }
        resp[1] = 0x00;
        uint16_t pos = 2;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            size_t nl = strlen(ent->d_name);
            if (pos + nl + 1u >= resp_cap || pos + nl + 1u > 200u) break;
            memcpy(resp + pos, ent->d_name, nl);
            pos = (uint16_t)(pos + nl);
            resp[pos++] = '\n';
        }
        closedir(d);
        *resp_len = pos;
        return 0;
    }

    /* 0x65..0x67：通用 SD 卡媒体高速上传（16 KiB RAM 写缓冲，0=/sdcard/music, 1=/sdcard/vocab, 2=/sdcard/vocab_audio, 3=/sdcard/memo, 4=/sdcard/countdays） */
    {
        static FILE *s_up_fp;
        static uint8_t s_up_buf[16384];
        static uint32_t s_up_buf_len;
        static char s_up_tmp[128];
        static char s_up_dst[128];
        static uint32_t s_up_total;
        static uint32_t s_up_written;
        static uint32_t s_up_last_ack;

        if (op == 0x65u) {
            /* [dir_id u8][total u32 BE][filename 1..48B] */
            if (s_up_fp) { fclose(s_up_fp); s_up_fp = NULL; }
            s_up_buf_len = 0;
            if (len < 6u) { resp[0] = op; resp[1] = 0xFD; *resp_len = 2; return 0; }
            uint8_t dir_id = data[0];
            const char *dir = (dir_id == 0u) ? "/sdcard/music"
                            : (dir_id == 1u) ? "/sdcard/vocab"
                            : (dir_id == 2u) ? "/sdcard/vocab_audio"
                            : (dir_id == 3u) ? "/sdcard/memo"
                            : (dir_id == 4u) ? "/sdcard/countdays" : NULL;
            if (!dir) { resp[0] = op; resp[1] = 0xFD; *resp_len = 2; return 0; }
            s_up_total = ((uint32_t)data[1] << 24) | ((uint32_t)data[2] << 16) |
                         ((uint32_t)data[3] << 8)  | (uint32_t)data[4];
            size_t nlen = (size_t)(len - 5u);
            if (nlen == 0 || nlen > 48u) { resp[0] = op; resp[1] = 0xFD; *resp_len = 2; return 0; }
            char safe[52];
            size_t si = 0;
            for (size_t i = 0; i < nlen && si < 48u; i++) {
                char c = (char)data[5u + i];
                if (c == '/' || c == '\\' || c == ':' || c == '\0') c = '_';
                safe[si++] = c;
            }
            safe[si] = '\0';
            if (strstr(safe, "..") != NULL) { resp[0] = op; resp[1] = 0xFD; *resp_len = 2; return 0; }

            (void)mkdir(dir, 0775);
            snprintf(s_up_dst, sizeof(s_up_dst), "%s/%s", dir, safe);
            snprintf(s_up_tmp, sizeof(s_up_tmp), "%s/.up.tmp", dir);
            s_up_fp = fopen(s_up_tmp, "wb");
            if (!s_up_fp) { resp[0] = op; resp[1] = 0xFF; *resp_len = 2; return 0; }
            s_up_written = 0;
            s_up_last_ack = 0;
#ifdef ESP_PLATFORM
            mp_ble_set_upload_active(1);
#endif
            resp[0] = op;
            resp[1] = 0x00;
            *resp_len = 2;
            return 0;
        }
        if (op == 0x66u) {
            /* [seq u16 BE][data 1..243B]：先写入 16 KiB RAM 缓冲，攒满再批量落盘 SD 卡 */
            if (!s_up_fp || len <= 2u) { resp[0] = op; resp[1] = 0xFE; *resp_len = 2; return 0; }
            size_t dlen = (size_t)(len - 2u);
            if (s_up_buf_len + dlen > sizeof(s_up_buf)) {
                if (fwrite(s_up_buf, 1, s_up_buf_len, s_up_fp) != s_up_buf_len) {
                    fclose(s_up_fp); s_up_fp = NULL; s_up_buf_len = 0;
                    resp[0] = op; resp[1] = 0xFF; *resp_len = 2;
                    return 0;
                }
                s_up_buf_len = 0;
            }
            memcpy(s_up_buf + s_up_buf_len, data + 2u, dlen);
            s_up_buf_len += (uint32_t)dlen;
            s_up_written += (uint32_t)dlen;
            if (s_up_written >= s_up_total && s_up_buf_len > 0u) {
                if (fwrite(s_up_buf, 1, s_up_buf_len, s_up_fp) != s_up_buf_len) {
                    fclose(s_up_fp); s_up_fp = NULL; s_up_buf_len = 0;
                    resp[0] = op; resp[1] = 0xFF; *resp_len = 2;
                    return 0;
                }
                s_up_buf_len = 0;
            }
            /* 每 8 KiB 回一次水位：减少通知往返，配合 App 的 12 KiB 滑窗。 */
            if ((s_up_written - s_up_last_ack) >= 8192u || s_up_written >= s_up_total) {
                s_up_last_ack = s_up_written;
                resp[0] = op;
                resp[1] = 0x00;
                resp[2] = (uint8_t)(s_up_written >> 24);
                resp[3] = (uint8_t)(s_up_written >> 16);
                resp[4] = (uint8_t)(s_up_written >> 8);
                resp[5] = (uint8_t)(s_up_written);
                *resp_len = 6;
            } else {
                *resp_len = 0;
            }
            return 0;
        }
        if (op == 0x67u) {
            /* 结束上传：刷空剩余 RAM 缓冲、落盘重命名并重扫 SD 曲库/词书 */
            if (s_up_fp) {
                if (s_up_buf_len > 0u) {
                    (void)fwrite(s_up_buf, 1, s_up_buf_len, s_up_fp);
                    s_up_buf_len = 0;
                }
                fflush(s_up_fp);
                fclose(s_up_fp);
                s_up_fp = NULL;
                (void)remove(s_up_dst);
                (void)rename(s_up_tmp, s_up_dst);
            }
#ifdef ESP_PLATFORM
            mp_ble_set_upload_active(0);
#endif
            mp_custom_rescan_media();
            resp[0] = op;
            resp[1] = 0x00;
            resp[2] = (uint8_t)(s_up_written >> 24);
            resp[3] = (uint8_t)(s_up_written >> 16);
            resp[4] = (uint8_t)(s_up_written >> 8);
            resp[5] = (uint8_t)(s_up_written);
            *resp_len = 6;
            return 0;
        }
    }

    (void)data; (void)len;
    return -1;
}
