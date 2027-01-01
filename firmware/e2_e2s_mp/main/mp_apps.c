/* mp_apps.c — 应用网格与内置小工具。
 *
 * 9 个应用：日历 / 时钟 / 倒计时 / 秒表 / 文件管理 / 单词(跳转既有 VOCAB 屏) /
 * 计算器 / 倒数日 / 备忘录。全部状态驻留 .bss，不占用主任务栈。
 *
 * 约定：
 *   - 长按 ▶ 不被应用消费，交给全局按键分发；
 *   - 长按 × 在应用内=退出到应用网格（网格自身=回主界面）；
 *   - 短按 ▭ 不在本模块处理（由全局拦截为锁屏）；
 *   - 文件删除只允许 /sdcard/ 下且不位于 /sdcard/mp（其余只读）。
 */
#include "mp_apps.h"

#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "gfx.h"
#include "input.h"
#include "mp_audio.h"
#include "mp_custom.h"
#include "mp_font.h"
#include "mp_hints.h"
#include "mp_ui.h"

/* ------------------------------------------------------------------ *
 * 常量与状态
 * ------------------------------------------------------------------ */
#define APPS_COUNT 9
#define APPS_PAGE 6
#define APPS_NAME 48
#define APPS_PATH 96
#define APPS_FILE_MAX 12
#define APPS_MEMO_MAX 8
#define APPS_CD_MAX 8
#define APPS_MEMO_BYTES 1024
#define APPS_DIR_FILES "/sdcard"
#define APPS_DIR_MEMO "/sdcard/memo"
#define APPS_DIR_CD "/sdcard/countdays"
#define APPS_PROTECTED_DIR "/sdcard/mp"

typedef struct {
    char title[APPS_NAME];
    int16_t year;
    uint8_t month, day;
} app_day_item_t;

typedef struct {
    uint8_t grid_sel;
    int16_t cal_year;
    uint8_t cal_month;
    uint8_t cal_valid;

    uint8_t cd_h, cd_m, cd_s;
    uint8_t cd_field;
    uint8_t cd_running, cd_ringing;
    uint32_t cd_left_ms, cd_last_ms;
    uint32_t cd_last_sec;

    uint8_t clk_last_sec;

    uint8_t st_running;
    uint32_t st_accum_ms, st_last_ms, st_disp_ms;
    uint32_t st_last_sec;

    char files_path[APPS_PATH];
    char files_names[APPS_FILE_MAX][APPS_NAME];
    uint8_t files_is_dir[APPS_FILE_MAX];
    uint8_t files_n, files_sel, files_confirm, files_protect, files_err;

    app_day_item_t cd[APPS_CD_MAX];
    uint8_t cd_n, cd_sel;

    char memo_names[APPS_MEMO_MAX][APPS_NAME];
    uint8_t memo_n, memo_sel, memo_view;
    char memo_buf[APPS_MEMO_BYTES];

    uint8_t calc_row, calc_col;
    char calc_in[12];
    char calc_disp[32];
    uint8_t calc_len, calc_dot, calc_fresh, calc_err;
    uint8_t calc_op;
    int64_t calc_acc;

    uint8_t flash;
} apps_state_t;

static apps_state_t s;

static const char *const k_app_names[APPS_COUNT] = {
    "日历", "时钟", "倒计时", "秒表", "文件管理", "单词", "计算器", "倒数日", "备忘录"
};

static const uint8_t k_app_screens[APPS_COUNT] = {
    MP_SCREEN_APP_CALENDAR, MP_SCREEN_APP_CLOCK, MP_SCREEN_APP_COUNTDOWN,
    MP_SCREEN_APP_STOPWATCH, MP_SCREEN_APP_FILES, MP_SCREEN_VOCAB_BOOKS,
    MP_SCREEN_APP_CALC, MP_SCREEN_APP_COUNTDAY, MP_SCREEN_APP_MEMO
};

/* 图标按应用身份映射，不依赖网格索引，避免增删/挪动应用时图标错位。 */
typedef enum {
    APP_ICON_CALENDAR = 0,
    APP_ICON_CLOCK,
    APP_ICON_COUNTDOWN,
    APP_ICON_STOPWATCH,
    APP_ICON_FILES,
    APP_ICON_VOCAB,
    APP_ICON_CALC,
    APP_ICON_COUNTDAY,
    APP_ICON_MEMO,
} app_icon_id_t;

static const uint8_t k_app_icons[APPS_COUNT] = {
    APP_ICON_CALENDAR, APP_ICON_CLOCK, APP_ICON_COUNTDOWN,
    APP_ICON_STOPWATCH, APP_ICON_FILES, APP_ICON_VOCAB,
    APP_ICON_CALC, APP_ICON_COUNTDAY, APP_ICON_MEMO
};

static const char *const k_btn[4][5] = {
    {"7", "8", "9", "÷", "C"},
    {"4", "5", "6", "×", "退"},
    {"1", "2", "3", "-", "√"},
    {"0", ".", "=", "+", "退出"},
};

/* ------------------------------------------------------------------ *
 * 小工具
 * ------------------------------------------------------------------ */
static void app_copy(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (cap == 0) {
        return;
    }
    if (src != NULL) {
        while (src[i] != '\0' && i + 1 < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static bool app_join(char *dst, size_t cap, const char *dir, const char *name)
{
    size_t n = 0;
    if (cap == 0) {
        return false;
    }
    while (dir != NULL && *dir != '\0' && n + 1 < cap) {
        dst[n++] = *dir++;
    }
    if (n > 0 && dst[n - 1] != '/' && n + 1 < cap) {
        dst[n++] = '/';
    }
    while (name != NULL && *name != '\0' && n + 1 < cap) {
        dst[n++] = *name++;
    }
    dst[n] = '\0';
    return n + 1 < cap;
}

static bool app_has_suffix_ci(const char *name, const char *suffix)
{
    size_t ln = strlen(name);
    size_t ls = strlen(suffix);
    if (ln < ls) {
        return false;
    }
    for (size_t i = 0; i < ls; i++) {
        char a = name[ln - ls + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

static void app_strip_txt(char *name)
{
    size_t ln = strlen(name);
    if (ln > 4 && app_has_suffix_ci(name, ".txt")) {
        name[ln - 4] = '\0';
    }
}

/* ---------- 日期算法（Howard Hinnant, 1970..2200） ---------- */
static int32_t app_days_from_civil(int y, unsigned m, unsigned d)
{
    int yy = y - (m <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int32_t)era * 146097 + (int32_t)doe - 719468;
}

static void app_civil_from_days(int32_t z, int *y, unsigned *m, unsigned *d)
{
    int32_t zz = z + 719468;
    int era = (zz >= 0 ? zz : zz - 146096) / 146097;
    unsigned doe = (unsigned)(zz - era * 146097);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int yy = (int)yoe + era * 400;
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    *d = doy - (153u * mp + 2u) / 5u + 1u;
    *m = mp + (mp < 10u ? 3u : (unsigned)-9);
    *y = yy + (*m <= 2u ? 1 : 0);
}

static unsigned app_month_days(int y, unsigned m)
{
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    unsigned v = (m >= 1 && m <= 12) ? days[m - 1] : 30;
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) {
        v = 29;
    }
    return v;
}

typedef struct {
    int year;
    unsigned month, day, week, hour, min, sec;
} app_time_t;

static bool app_time_now(app_time_t *t)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) {
        return false;
    }
    long long sec = (long long)tv.tv_sec;
    if (sec < 946684800LL || sec >= 4102444800LL) {
        return false;
    }
    uint32_t ux = (uint32_t)sec;
    int32_t days = (int32_t)(ux / 86400u);
    app_civil_from_days(days, &t->year, &t->month, &t->day);
    int w = (int)((days + 3) % 7);
    if (w < 0) {
        w += 7;
    }
    t->week = (unsigned)(w + 1);
    t->hour = (ux / 3600u) % 24u;
    t->min = (ux / 60u) % 60u;
    t->sec = ux % 60u;
    return true;
}

static void app_time_safe(app_time_t *t)
{
    if (!app_time_now(t)) {
        t->year = 2027;
        t->month = 1;
        t->day = 1;
        t->week = 5;
        t->hour = 0;
        t->min = 0;
        t->sec = 0;
    }
}

/* ------------------------------------------------------------------ *
 * 绘制助手
 * ------------------------------------------------------------------ */
static void apps_rrect_fill(uint8_t *fb, int x, int y, int w, int h, int black)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    if (w < 4 || h < 4) {
        gfx_rect(fb, x, y, w, h, black);
        return;
    }
    gfx_rect(fb, x + 1, y, w - 2, h, black);
    gfx_rect(fb, x, y + 1, w, h - 2, black);
}

static void apps_rrect_frame(uint8_t *fb, int x, int y, int w, int h, int black)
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

static void apps_dotted_hline(uint8_t *fb, int x0, int x1, int y)
{
    for (int x = x0; x <= x1; x += 3) {
        gfx_px(fb, x, y, 1);
    }
}

static void apps_hint(uint8_t *fb, const char *text)
{
    gfx_hline(fb, 8, 241, 103, 1);
    mp_utf8_draw_center_px(fb, 107, text, 10, 1);
}

static void apps_status(uint8_t *fb, const mp_ui_state_t *st, const char *title)
{
    mp_utf8_draw_px(fb, 8, 2, title, 12, 110, 1);
    if (st->time_valid) {
        char tb[8];
        snprintf(tb, sizeof(tb), "%02u:%02u", (unsigned)(st->hour % 24u), (unsigned)(st->min % 60u));
        int tw = mp_utf8_width_px(tb, 12);
        mp_utf8_draw_px(fb, 125 - tw / 2, 2, tb, 12, 80, 1);
    }
    mp_ui_battery(fb, MP_BATT_X, MP_BATT_Y, st->battery, st->battery_valid, st->charging);
    gfx_hline(fb, 0, MP_FB_W - 1, 18, 1);
}

/* 16x16 应用图标（简约单线）。fg=0 时在反色背景上以白色擦除绘制。 */
static void app_icon(uint8_t *fb, uint8_t id, int x, int y, int fg)
{
    switch ((app_icon_id_t)id) {
    case APP_ICON_CALENDAR: /* 日历 */
        apps_rrect_frame(fb, x, y, 16, 15, fg);
        gfx_hline(fb, x + 1, x + 14, y + 4, fg);
        gfx_px(fb, x + 4, y + 2, fg);
        gfx_px(fb, x + 4, y + 3, fg);
        gfx_px(fb, x + 11, y + 2, fg);
        gfx_px(fb, x + 11, y + 3, fg);
        for (int i = 0; i < 3; i++) {
            gfx_px(fb, x + 3 + i * 4, y + 8, fg);
            gfx_px(fb, x + 3 + i * 4, y + 11, fg);
        }
        break;
    case APP_ICON_CLOCK: /* 时钟 */
        apps_rrect_frame(fb, x + 1, y + 1, 14, 14, fg);
        gfx_vline(fb, x + 8, y + 4, y + 8, fg);
        gfx_hline(fb, x + 8, x + 11, y + 8, fg);
        break;
    case APP_ICON_COUNTDOWN: /* 倒计时（沙漏） */
        gfx_hline(fb, x + 4, x + 11, y + 1, fg);
        gfx_hline(fb, x + 4, x + 11, y + 14, fg);
        for (int r = 0; r < 5; r++) {
            gfx_px(fb, x + 4 + r, y + 2 + r, fg);
            gfx_px(fb, x + 11 - r, y + 2 + r, fg);
            gfx_px(fb, x + 4 + r, y + 12 - r, fg);
            gfx_px(fb, x + 11 - r, y + 12 - r, fg);
        }
        gfx_hline(fb, x + 7, x + 8, y + 7, fg);
        break;
    case APP_ICON_STOPWATCH: /* 秒表 */
        apps_rrect_frame(fb, x + 3, y + 3, 10, 11, fg);
        gfx_hline(fb, x + 6, x + 9, y + 1, fg);
        gfx_vline(fb, x + 7, y + 1, y + 3, fg);
        gfx_hline(fb, x + 8, x + 8, y + 5, fg);
        gfx_vline(fb, x + 8, y + 5, y + 8, fg);
        break;
    case APP_ICON_FILES: /* 文件管理 */
        gfx_hline(fb, x + 1, x + 6, y + 2, fg);
        gfx_vline(fb, x + 1, y + 2, y + 4, fg);
        gfx_vline(fb, x + 6, y + 2, y + 4, fg);
        apps_rrect_frame(fb, x + 1, y + 4, 14, 10, fg);
        gfx_hline(fb, x + 4, x + 11, y + 8, fg);
        break;
    case APP_ICON_VOCAB: /* 单词 */
        apps_rrect_frame(fb, x + 1, y + 1, 14, 14, fg);
        mp_utf8_draw_px(fb, x + 3, y + 4, "Aa", 10, 11, fg);
        break;
    case APP_ICON_CALC: /* 计算器 */
        apps_rrect_frame(fb, x + 1, y + 1, 14, 14, fg);
        gfx_hline(fb, x + 2, x + 13, y + 5, fg);
        for (int i = 0; i < 3; i++) {
            gfx_hline(fb, x + 3, x + 5, y + 8 + i * 2, fg);
            gfx_hline(fb, x + 8, x + 10, y + 8 + i * 2, fg);
        }
        break;
    case APP_ICON_COUNTDAY: /* 倒数日 */
        apps_rrect_frame(fb, x + 1, y + 2, 14, 13, fg);
        gfx_hline(fb, x + 2, x + 13, y + 6, fg);
        mp_utf8_draw_px(fb, x + 5, y + 5, "5", 10, 8, fg);
        break;
    case APP_ICON_MEMO: /* 备忘录 */
    default:
        apps_rrect_frame(fb, x + 2, y + 1, 12, 14, fg);
        for (int i = 0; i < 4; i++) {
            gfx_hline(fb, x + 4, x + 11, y + 4 + i * 3, fg);
        }
        break;
    }
}

/* ------------------------------------------------------------------ *
 * 应用导航
 * ------------------------------------------------------------------ */
static uint8_t app_index_from_screen(uint8_t screen)
{
    for (uint8_t i = 0; i < APPS_COUNT; i++) {
        if (k_app_screens[i] == screen) {
            return i;
        }
    }
    /* 背单词的三个屏都属于“单词”入口（按当前网格顺序查表，避免写死索引）。 */
    if (screen == MP_SCREEN_VOCAB_BOOKS || screen == MP_SCREEN_VOCAB_STUDY ||
        screen == MP_SCREEN_VOCAB_SUMMARY) {
        for (uint8_t i = 0; i < APPS_COUNT; i++) {
            if (k_app_screens[i] == MP_SCREEN_VOCAB_BOOKS) {
                return i;
            }
        }
    }
    return 0;
}

static void apps_stop_ring(void)
{
    if (s.cd_ringing) {
        mp_audio_stop();
        s.cd_ringing = 0;
    }
}

static void apps_exit_to_grid(uint8_t from_screen)
{
    apps_stop_ring();
    s.grid_sel = app_index_from_screen(from_screen);
    mp_apps_nav(MP_SCREEN_APPS_GRID);
}

/* ------------------------------------------------------------------ *
 * 应用网格
 * ------------------------------------------------------------------ */
static void grid_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "应用");
    uint8_t page = (uint8_t)(s.grid_sel / APPS_PAGE);
    char pg[8];
    snprintf(pg, sizeof(pg), "%u/2", (unsigned)(page + 1u));
    /* 页码紧跟状态栏标题，避免与右侧电池图标重叠。 */
    int pg_x = 8 + mp_utf8_width_px("应用", 12) + 5;
    mp_utf8_draw_px(fb, pg_x, 4, pg, 10, 20, 1);

    for (uint8_t k = 0; k < APPS_PAGE; k++) {
        uint8_t id = (uint8_t)(page * APPS_PAGE + k);
        if (id >= APPS_COUNT) {
            break;
        }
        int col = (int)(k % 3u);
        int row = (int)(k / 3u);
        int x = 8 + col * 79;
        int y = 22 + row * 38;
        bool sel = (s.grid_sel == id);
        if (sel) {
            apps_rrect_fill(fb, x, y, 76, 34, 1);
        } else {
            apps_rrect_frame(fb, x, y, 76, 34, 1);
        }
        int fg = sel ? 0 : 1;
        app_icon(fb, k_app_icons[id], x + 5, y + 9, fg);
        mp_utf8_draw_px(fb, x + 25, y + 12, k_app_names[id], 10, 48, fg);
    }
    apps_hint(fb, "[◀▶]选应用  [○]进入  [×]退出");
}

static bool grid_key(uint8_t key, uint8_t ev)
{
    if (ev == KEY_EV_LONG && key == KEY_MENU) {
        mp_apps_nav(MP_SCREEN_HOME);
        return true;
    }
    if (ev != KEY_EV_CLICK) {
        return false;
    }
    if (key == KEY_PREV) {
        s.grid_sel = (uint8_t)((s.grid_sel + APPS_COUNT - 1u) % APPS_COUNT);
        mp_apps_commit();
        return true;
    }
    if (key == KEY_NEXT) {
        s.grid_sel = (uint8_t)((s.grid_sel + 1u) % APPS_COUNT);
        mp_apps_commit();
        return true;
    }
    if (key == KEY_OK) {
        uint8_t scr = k_app_screens[s.grid_sel];
        if (scr == MP_SCREEN_VOCAB_BOOKS) {
            mp_custom_rescan_media();
        }
        mp_apps_nav(scr);
        return true;
    }
    if (key == KEY_MENU) {
        mp_apps_nav(MP_SCREEN_HOME);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 日历（公历月历 + 星期行）
 * ------------------------------------------------------------------ */
static void calendar_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "日历");
    static const char *const wd[7] = {"一", "二", "三", "四", "五", "六", "日"};
    if (!s.cal_valid) {
        app_time_t t;
        app_time_safe(&t);
        s.cal_year = (int16_t)t.year;
        s.cal_month = (uint8_t)t.month;
        s.cal_valid = 1;
    }
    char hdr[24];
    snprintf(hdr, sizeof(hdr), "%d年%u月", (int)s.cal_year, (unsigned)s.cal_month);
    mp_utf8_draw_center_px(fb, 22, hdr, 12, 1);

    const int colw = 20;
    const int col0 = (MP_FB_W - 7 * colw) / 2;
    for (int c = 0; c < 7; c++) {
        int colx = col0 + c * colw;
        int w = mp_utf8_width_px(wd[c], 10);
        mp_utf8_draw_px(fb, colx + (colw - w) / 2, 38, wd[c], 10, colw, 1);
    }

    int32_t first = app_days_from_civil((int)s.cal_year, (unsigned)s.cal_month, 1u);
    int32_t wd0 = (first + 3) % 7;
    if (wd0 < 0) {
        wd0 += 7;
    }
    unsigned nd = app_month_days((int)s.cal_year, (unsigned)s.cal_month);
    for (unsigned day = 1; day <= nd; day++) {
        int idx = (int)wd0 + (int)day - 1;
        int row = idx / 7;
        int col = idx % 7;
        if (row > 5) {
            break;
        }
        int y = 50 + row * 8;
        int colx = col0 + col * colw;
        char ds[4];
        snprintf(ds, sizeof(ds), "%u", day);
        int tw = mp_utf8_width_px(ds, 10);
        int tx = colx + (colw - tw) / 2;
        bool today = (st->year == (uint16_t)s.cal_year && st->month == s.cal_month &&
                      st->day == day);
        if (today) {
            apps_rrect_fill(fb, colx + colw / 2 - 7, y - 1, 14, 11, 1);
            mp_utf8_draw_px(fb, tx, y, ds, 10, colw, 0);
        } else {
            mp_utf8_draw_px(fb, tx, y, ds, 10, colw, 1);
        }
    }
    apps_hint(fb, "[◀▶]换月  [×]返回");
}

static bool calendar_key(uint8_t key, uint8_t ev)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG && key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_CALENDAR);
        return true;
    }
    if (ev == KEY_EV_LONG) {
        return false;
    }
    if (!s.cal_valid) {
        app_time_t t;
        app_time_safe(&t);
        s.cal_year = (int16_t)t.year;
        s.cal_month = (uint8_t)t.month;
        s.cal_valid = 1;
    }
    if (key == KEY_PREV) {
        if (s.cal_month <= 1) {
            s.cal_month = 12;
            s.cal_year--;
        } else {
            s.cal_month--;
        }
        mp_apps_commit();
        return true;
    }
    if (key == KEY_NEXT) {
        if (s.cal_month >= 12) {
            s.cal_month = 1;
            s.cal_year++;
        } else {
            s.cal_month++;
        }
        mp_apps_commit();
        return true;
    }
    if (key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_CALENDAR);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 时钟（系统时间）
 * ------------------------------------------------------------------ */
static uint32_t cd_left_secs(void)
{
    /* 剩余毫秒向上取整：避免 59.9 s 被截成 58，保证每秒恰好少 1。 */
    return (s.cd_left_ms + 999u) / 1000u;
}

static void cd_fields(uint8_t *h, uint8_t *m, uint8_t *sec)
{
    if (s.cd_left_ms > 0) {
        uint32_t t = cd_left_secs();
        *h = (uint8_t)((t / 3600u) % 100u);
        *m = (uint8_t)((t / 60u) % 60u);
        *sec = (uint8_t)(t % 60u);
    } else if (s.cd_ringing) {
        *h = 0;
        *m = 0;
        *sec = 0;
    } else {
        *h = s.cd_h;
        *m = s.cd_m;
        *sec = s.cd_s;
    }
}

static void cd_begin_edit(void)
{
    if (s.cd_left_ms > 0) {
        uint32_t t = cd_left_secs();
        s.cd_h = (uint8_t)((t / 3600u) % 100u);
        s.cd_m = (uint8_t)((t / 60u) % 60u);
        s.cd_s = (uint8_t)(t % 60u);
        s.cd_left_ms = 0;
    }
}

static void clock_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "时钟");
    app_time_t t;
    app_time_safe(&t);
    char ds[48];
    const char *wdn[7] = {"一", "二", "三", "四", "五", "六", "日"};
    unsigned wi = (t.week >= 1 && t.week <= 7) ? (t.week - 1) : 0;
    snprintf(ds, sizeof(ds), "%d年%u月%u日 周%s", t.year, t.month, t.day, wdn[wi]);
    mp_utf8_draw_center_px(fb, 24, ds, 12, 1);

    char tm[8];
    snprintf(tm, sizeof(tm), "%02u:%02u", t.hour, t.min);
    int w = mp_gfx_width(&Inter_Clock_66, tm);
    int x = (MP_FB_W - w) / 2;
    if (x < 4) {
        x = 4;
    }
    mp_gfx_text(fb, &Inter_Clock_66, x, 86, tm);

    /* 秒数靠右缘单独绘制，避开大号 HH:MM 的分钟部分。 */
    char ss[4];
    snprintf(ss, sizeof(ss), "%02u", t.sec);
    int sw = mp_utf8_width_px(ss, 12);
    int sx = MP_FB_W - 8 - sw;
    if (sx < 0) {
        sx = 0;
    }
    mp_utf8_draw_px(fb, sx, 62, ss, 12, sw, 1);
    apps_hint(fb, "[○]同步时间  [×]退出");
}

static bool clock_key(uint8_t key, uint8_t ev, uint32_t now)
{
    (void)now;
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG) {
        return false; /* 长按 ▶ 留给全局；长按 × 由 mp_apps_key 统一退出 */
    }
    if (key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_CLOCK);
        return true;
    }
    if (key == KEY_OK) {
        mp_apps_request_time_sync();
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 倒计时（独立应用，原时钟内倒计时迁出）
 * ------------------------------------------------------------------ */
static void countdown_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "倒计时");
    uint8_t vals[3];
    cd_fields(&vals[0], &vals[1], &vals[2]);
    static const char *const lbl[3] = {"时", "分", "秒"};
    static const int bx[3] = {20, 96, 172};
    for (int i = 0; i < 3; i++) {
        int lw = mp_utf8_width_px(lbl[i], 10);
        mp_utf8_draw_px(fb, bx[i] + (58 - lw) / 2, 22, lbl[i], 10, 30, 1);
    }
    char num[4];
    for (int i = 0; i < 3; i++) {
        snprintf(num, sizeof(num), "%02u", (unsigned)vals[i]);
        int nw = mp_gfx_width(&Inter_Num_26, num);
        int nx = bx[i] + (58 - nw) / 2;
        bool editing = (i == (int)s.cd_field) && !s.cd_running && !s.cd_ringing;
        if (editing) {
            apps_rrect_fill(fb, bx[i] + 2, 34, 54, 32, 1);
            mp_gfx_text_color(fb, &Inter_Num_26, nx, 60, num, 0);
        } else {
            mp_gfx_text(fb, &Inter_Num_26, nx, 60, num);
        }
    }
    mp_gfx_text(fb, &Inter_Num_26, 87, 60, ":");
    mp_gfx_text(fb, &Inter_Num_26, 163, 60, ":");

    const char *line = "";
    if (s.cd_ringing) {
        line = "时间到";
    } else if (s.cd_running) {
        line = "倒计时中";
    } else if (s.cd_left_ms > 0) {
        line = "已暂停";
    }
    if (line[0] != '\0') {
        mp_utf8_draw_center_px(fb, 82, line, 10, 1);
    }
    apps_hint(fb, "[◀▶]调 长按[○]位 [○]启停 [×]清零");
}

static bool countdown_key(uint8_t key, uint8_t ev, uint32_t now)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG) {
        if (key == KEY_OK && !s.cd_running && !s.cd_ringing) {
            s.cd_field = (uint8_t)((s.cd_field + 1u) % 3u);
            mp_apps_commit();
            return true;
        }
        return false; /* 长按 ▶ 留给全局；长按 × 由 mp_apps_key 统一退出 */
    }
    if (key == KEY_MENU) {
        s.cd_running = 0;
        apps_stop_ring();
        s.cd_left_ms = 0;
        s.cd_h = 0;
        s.cd_m = 0;
        s.cd_s = 0;
        s.cd_field = 0;
        s.cd_last_sec = 0xFFFFFFFFu;
        mp_apps_commit();
        return true;
    }
    if (key == KEY_OK) {
        if (s.cd_ringing) {
            apps_stop_ring();
            mp_apps_commit();
            return true;
        }
        if (s.cd_running) {
            uint32_t el = now - s.cd_last_ms;
            if (el >= s.cd_left_ms) {
                s.cd_left_ms = 0;
                s.cd_running = 0;
                s.cd_ringing = 1;
                mp_audio_beep(true);
            } else {
                s.cd_left_ms -= el;
                s.cd_running = 0;
            }
            s.cd_last_sec = 0xFFFFFFFFu;
            mp_apps_commit();
            return true;
        }
        cd_begin_edit();
        uint32_t total = ((uint32_t)s.cd_h * 3600u + (uint32_t)s.cd_m * 60u + (uint32_t)s.cd_s) * 1000u;
        if (total == 0) {
            return true;
        }
        s.cd_left_ms = total;
        s.cd_running = 1;
        s.cd_last_ms = now;
        s.cd_last_sec = cd_left_secs();
        mp_apps_commit();
        return true;
    }
    if (key == KEY_PREV || key == KEY_NEXT) {
        if (s.cd_running || s.cd_ringing) {
            return true;
        }
        cd_begin_edit();
        int dir = (key == KEY_NEXT) ? 1 : -1;
        if (s.cd_field == 0) {
            int v = (int)s.cd_h + dir;
            if (v < 0) {
                v = 99;
            }
            if (v > 99) {
                v = 0;
            }
            s.cd_h = (uint8_t)v;
        } else if (s.cd_field == 1) {
            int v = (int)s.cd_m + dir;
            if (v < 0) {
                v = 59;
            }
            if (v > 59) {
                v = 0;
            }
            s.cd_m = (uint8_t)v;
        } else {
            int v = (int)s.cd_s + dir;
            if (v < 0) {
                v = 59;
            }
            if (v > 59) {
                v = 0;
            }
            s.cd_s = (uint8_t)v;
        }
        s.cd_last_sec = 0xFFFFFFFFu;
        mp_apps_commit();
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 秒表
 * ------------------------------------------------------------------ */
static void stopwatch_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "秒表");
    uint32_t ms = s.st_running ? s.st_disp_ms : s.st_accum_ms;
    uint32_t secs = ms / 1000u;
    uint32_t mins = secs / 60u;
    secs %= 60u;
    if (mins > 99u) {
        mins %= 100u;
    }
    char tb[16];
    snprintf(tb, sizeof(tb), "%02u:%02u", (unsigned)mins, (unsigned)secs);
    int w = mp_gfx_width(&Inter_Num_26, tb);
    int x = (MP_FB_W - w) / 2;
    if (x < 4) {
        x = 4;
    }
    mp_gfx_text(fb, &Inter_Num_26, x, 72, tb);
    mp_utf8_draw_center_px(fb, 82, s.st_running ? "计时中" : "已停止", 10, 1);
    apps_hint(fb, "[○]启停  [×]清零  长按[×]退出");
}

static bool stopwatch_key(uint8_t key, uint8_t ev, uint32_t now)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG && key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_STOPWATCH);
        return true;
    }
    if (ev == KEY_EV_LONG) {
        return false;
    }
    if (key == KEY_OK) {
        if (s.st_running) {
            s.st_accum_ms = s.st_accum_ms + (now - s.st_last_ms);
            s.st_running = 0;
            s.st_disp_ms = s.st_accum_ms;
        } else {
            s.st_running = 1;
            s.st_last_ms = now;
            s.st_disp_ms = s.st_accum_ms;
            s.st_last_sec = 0xFFFFFFFFu;
        }
        mp_apps_commit();
        return true;
    }
    if (key == KEY_MENU) {
        s.st_running = 0;
        s.st_accum_ms = 0;
        s.st_disp_ms = 0;
        s.st_last_sec = 0xFFFFFFFFu;
        mp_apps_commit();
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 倒数日（/sdcard/countdays 下的 .txt，首行含 YYYY-MM-DD）
 * ------------------------------------------------------------------ */
static bool app_is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool app_parse_int(const char *p, size_t n, int *out)
{
    int v = 0;
    for (size_t i = 0; i < n; i++) {
        if (!app_is_digit(p[i])) {
            return false;
        }
        v = v * 10 + (p[i] - '0');
    }
    *out = v;
    return true;
}

static bool app_find_date(const char *buf, int *y, unsigned *m, unsigned *d)
{
    size_t n = strlen(buf);
    for (size_t i = 0; i + 10 <= n; i++) {
        char c4 = buf[i + 4];
        char c7 = buf[i + 7];
        if ((c4 != '-' && c4 != '/' && c4 != '.') || c4 != c7) {
            continue;
        }
        int yy, mm, dd;
        if (!app_parse_int(buf + i, 4, &yy) || !app_parse_int(buf + i + 5, 2, &mm) ||
            !app_parse_int(buf + i + 8, 2, &dd)) {
            continue;
        }
        if (yy < 1970 || yy > 2200 || mm < 1 || mm > 12 || dd < 1 ||
            (unsigned)dd > app_month_days(yy, (unsigned)mm)) {
            continue;
        }
        *y = yy;
        *m = (unsigned)mm;
        *d = (unsigned)dd;
        return true;
    }
    return false;
}

static void cd_scan(void)
{
    s.cd_n = 0;
    s.cd_sel = 0;
    DIR *d = opendir(APPS_DIR_CD);
    if (d == NULL) {
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s.cd_n < APPS_CD_MAX) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        char path[APPS_PATH + APPS_NAME + 2];
        if (!app_join(path, sizeof(path), APPS_DIR_CD, ent->d_name)) {
            continue;
        }
        FILE *fp = fopen(path, "rb");
        if (fp == NULL) {
            continue;
        }
        char buf[160];
        size_t got = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        buf[got] = '\0';
        int y;
        unsigned m, dd;
        if (!app_find_date(buf, &y, &m, &dd)) {
            continue;
        }
        app_day_item_t *it = &s.cd[s.cd_n];
        app_copy(it->title, sizeof(it->title), ent->d_name);
        app_strip_txt(it->title);
        it->year = (int16_t)y;
        it->month = (uint8_t)m;
        it->day = (uint8_t)dd;
        s.cd_n++;
    }
    closedir(d);
}

static void cd_diff_text(const app_day_item_t *it, const mp_ui_state_t *st, char *out, size_t cap)
{
    int32_t today = app_days_from_civil((int)st->year, (unsigned)st->month, (unsigned)st->day);
    int32_t target = app_days_from_civil((int)it->year, (unsigned)it->month, (unsigned)it->day);
    int32_t diff = target - today;
    if (diff == 0) {
        app_copy(out, cap, "今天");
    } else if (diff > 0) {
        snprintf(out, cap, "%ld 天后", (long)diff);
    } else {
        snprintf(out, cap, "%ld 天前", (long)(-diff));
    }
}

static void countday_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "倒数日");
    if (s.cd_n == 0) {
        mp_utf8_draw_center_px(fb, 40, "暂无倒数日", 12, 1);
        mp_utf8_draw_center_px(fb, 60, "用手机 App 上传", 10, 1);
        apps_hint(fb, "长按[×]退出");
        return;
    }
    if (s.cd_sel >= s.cd_n) {
        s.cd_sel = (uint8_t)(s.cd_n - 1u);
    }
    uint16_t scroll = mp_ui_list_scroll(s.cd_sel, s.cd_n);
    for (uint8_t i = 0; i < MP_LIST_ROWS; i++) {
        uint16_t idx = (uint16_t)(scroll + i);
        if (idx >= s.cd_n) {
            break;
        }
        int y = 24 + (int)i * 19;
        bool sel = (idx == s.cd_sel);
        if (sel) {
            apps_rrect_fill(fb, 5, y - 2, 240, 16, 1);
        }
        int fg = sel ? 0 : 1;
        mp_utf8_draw_px(fb, 9, y, s.cd[idx].title, 10, 140, fg);
        char diff[24];
        cd_diff_text(&s.cd[idx], st, diff, sizeof(diff));
        int dw = mp_utf8_width_px(diff, 10);
        mp_utf8_draw_px(fb, 237 - dw, y, diff, 10, 60, fg);
    }
    apps_hint(fb, "[◀▶]选  [×]退出");
}

static bool countday_key(uint8_t key, uint8_t ev)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG && key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_COUNTDAY);
        return true;
    }
    if (ev == KEY_EV_LONG) {
        return false;
    }
    if (key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_COUNTDAY);
        return true;
    }
    if (s.cd_n > 0 && (key == KEY_PREV || key == KEY_NEXT)) {
        int dir = (key == KEY_NEXT) ? 1 : -1;
        int v = (int)s.cd_sel + dir;
        if (v < 0) {
            v = (int)s.cd_n - 1;
        }
        if (v >= (int)s.cd_n) {
            v = 0;
        }
        s.cd_sel = (uint8_t)v;
        mp_apps_commit();
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 备忘录（/sdcard/memo 下的 .txt）
 * ------------------------------------------------------------------ */
static void memo_scan(void)
{
    s.memo_n = 0;
    DIR *d = opendir(APPS_DIR_MEMO);
    if (d == NULL) {
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s.memo_n < APPS_MEMO_MAX) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        app_copy(s.memo_names[s.memo_n], APPS_NAME, ent->d_name);
        app_strip_txt(s.memo_names[s.memo_n]);
        s.memo_n++;
    }
    closedir(d);
}

static void memo_load(uint8_t idx)
{
    s.memo_buf[0] = '\0';
    if (idx >= s.memo_n) {
        return;
    }
    char path[APPS_PATH + APPS_NAME + 2];
    char full[APPS_NAME + 8];
    snprintf(full, sizeof(full), "%s.txt", s.memo_names[idx]);
    if (!app_join(path, sizeof(path), APPS_DIR_MEMO, full)) {
        return;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return;
    }
    size_t got = fread(s.memo_buf, 1, sizeof(s.memo_buf) - 1, fp);
    fclose(fp);
    s.memo_buf[got] = '\0';
    for (size_t i = 0; i < got; i++) {
        unsigned char c = (unsigned char)s.memo_buf[i];
        if (c < 0x20 || c == 0x7F) {
            s.memo_buf[i] = ' ';
        }
    }
}

static uint8_t app_utf8_step(const char *p, size_t remain)
{
    if (remain == 0) {
        return 0;
    }
    unsigned char c = (unsigned char)p[0];
    uint8_t n = 1;
    if (c < 0x80) {
        n = 1;
    } else if ((c & 0xE0) == 0xC0) {
        n = 2;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
    }
    if (n > remain) {
        n = 1;
    }
    return n;
}

static void memo_render_view(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "备忘录");
    char line[160];
    const char *p = s.memo_buf;
    size_t remain = strlen(s.memo_buf);
    int lines = 0;
    while (*p != '\0' && lines < 6) {
        size_t lb = 0;
        int lw = 0;
        while (*p != '\0') {
            uint8_t n = app_utf8_step(p, remain);
            if (n == 0) {
                break;
            }
            char tmp[8];
            if (n >= sizeof(tmp)) {
                n = 1;
            }
            memcpy(tmp, p, n);
            tmp[n] = '\0';
            int w = mp_utf8_width_px(tmp, 10);
            if (lw + w > 232 && lb > 0) {
                break;
            }
            if (lb + n + 1 >= sizeof(line)) {
                break;
            }
            memcpy(line + lb, p, n);
            lb += n;
            lw += w;
            p += n;
            remain -= n;
        }
        line[lb] = '\0';
        if (lb == 0) {
            break;
        }
        mp_utf8_draw_px(fb, 8, 24 + lines * 12, line, 10, 234, 1);
        lines++;
    }
    if (lines == 0) {
        mp_utf8_draw_center_px(fb, 52, "空白备忘录", 12, 1);
    }
    apps_hint(fb, "[×]返回列表");
}

static void memo_render(uint8_t *fb, const mp_ui_state_t *st)
{
    if (s.memo_view) {
        memo_render_view(fb, st);
        return;
    }
    apps_status(fb, st, "备忘录");
    if (s.memo_n == 0) {
        mp_utf8_draw_center_px(fb, 40, "暂无备忘录", 12, 1);
        mp_utf8_draw_center_px(fb, 60, "用手机 App 上传", 10, 1);
        apps_hint(fb, "长按[×]退出");
        return;
    }
    if (s.memo_sel >= s.memo_n) {
        s.memo_sel = (uint8_t)(s.memo_n - 1u);
    }
    uint16_t scroll = mp_ui_list_scroll(s.memo_sel, s.memo_n);
    for (uint8_t i = 0; i < MP_LIST_ROWS; i++) {
        uint16_t idx = (uint16_t)(scroll + i);
        if (idx >= s.memo_n) {
            break;
        }
        int y = 24 + (int)i * 19;
        bool sel = (idx == s.memo_sel);
        if (sel) {
            apps_rrect_fill(fb, 5, y - 2, 240, 16, 1);
        }
        mp_utf8_draw_px(fb, 9, y, s.memo_names[idx], 10, 226, sel ? 0 : 1);
    }
    apps_hint(fb, "[◀▶]选  [○]看  [×]退出");
}

static bool memo_key(uint8_t key, uint8_t ev)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG && key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_MEMO);
        return true;
    }
    if (ev == KEY_EV_LONG) {
        return false;
    }
    if (s.memo_view) {
        if (key == KEY_MENU || key == KEY_OK) {
            s.memo_view = 0;
            mp_apps_commit();
            return true;
        }
        return false;
    }
    if (key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_MEMO);
        return true;
    }
    if (key == KEY_OK) {
        if (s.memo_n > 0) {
            if (s.memo_sel >= s.memo_n) {
                s.memo_sel = (uint8_t)(s.memo_n - 1u);
            }
            memo_load(s.memo_sel);
            s.memo_view = 1;
            mp_apps_commit();
        }
        return true;
    }
    if (s.memo_n > 0 && (key == KEY_PREV || key == KEY_NEXT)) {
        int dir = (key == KEY_NEXT) ? 1 : -1;
        int v = (int)s.memo_sel + dir;
        if (v < 0) {
            v = (int)s.memo_n - 1;
        }
        if (v >= (int)s.memo_n) {
            v = 0;
        }
        s.memo_sel = (uint8_t)v;
        mp_apps_commit();
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 文件管理（/ 根浏览；仅 /sdcard/mp 只读保护；确认后删除）
 * ------------------------------------------------------------------ */
static void files_add(const char *name, bool is_dir)
{
    if (s.files_n >= APPS_FILE_MAX) {
        return;
    }
    app_copy(s.files_names[s.files_n], APPS_NAME, name);
    s.files_is_dir[s.files_n] = is_dir ? 1 : 0;
    s.files_n++;
}

static void files_scan(void)
{
    s.files_n = 0;
    s.files_sel = 0;
    s.files_confirm = 0;
    s.files_protect = 0;
    s.files_err = 0;
    bool is_root = (strcmp(s.files_path, "/") == 0);
    if (is_root) {
        files_add("sdcard", true);
    }
    DIR *d = opendir(s.files_path);
    if (d == NULL) {
        if (s.files_n == 0) {
            s.files_err = 1;
        }
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && s.files_n < APPS_FILE_MAX) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        if (is_root && strcmp(ent->d_name, "sdcard") == 0) {
            continue;
        }
        char full[APPS_PATH + APPS_NAME + 2];
        if (!app_join(full, sizeof(full), s.files_path, ent->d_name)) {
            continue;
        }
        struct stat stbuf;
        bool is_dir = (stat(full, &stbuf) == 0 && S_ISDIR(stbuf.st_mode));
        files_add(ent->d_name, is_dir);
    }
    closedir(d);
}

static bool files_full_path(char *out, size_t cap)
{
    if (s.files_n == 0 || s.files_sel >= s.files_n) {
        return false;
    }
    return app_join(out, cap, s.files_path, s.files_names[s.files_sel]);
}

static bool files_deletable(const char *path)
{
    if (strncmp(path, APPS_DIR_FILES "/", sizeof(APPS_DIR_FILES)) != 0) {
        return false;
    }
    const char *rest = path + strlen(APPS_DIR_FILES) + 1; /* 指向 /sdcard/ 之后的片段 */
    if (strncmp(rest, "mp", 2) == 0 && (rest[2] == '\0' || rest[2] == '/')) {
        return false;
    }
    return true;
}

static void files_enter_selected(void)
{
    if (s.files_n == 0 || s.files_sel >= s.files_n) {
        return;
    }
    if (!s.files_is_dir[s.files_sel]) {
        return;
    }
    char next[APPS_PATH];
    if (strcmp(s.files_path, "/") == 0) {
        if (snprintf(next, sizeof(next), "/%s", s.files_names[s.files_sel]) < 0 ||
            strlen(next) + 1 >= APPS_PATH) {
            return;
        }
    } else {
        if (!app_join(next, sizeof(next), s.files_path, s.files_names[s.files_sel])) {
            return;
        }
    }
    if (strlen(next) >= APPS_PATH - 1) {
        return;
    }
    app_copy(s.files_path, sizeof(s.files_path), next);
    files_scan();
}

static void files_go_parent(void)
{
    if (strcmp(s.files_path, "/") == 0) {
        apps_exit_to_grid(MP_SCREEN_APP_FILES);
        return;
    }
    char *slash = strrchr(s.files_path, '/');
    if (slash == NULL || slash == s.files_path) {
        app_copy(s.files_path, sizeof(s.files_path), "/");
    } else {
        *slash = '\0';
    }
    files_scan();
}

static void files_delete_selected(void)
{
    char full[APPS_PATH + APPS_NAME + 2];
    if (!files_full_path(full, sizeof(full))) {
        s.files_confirm = 0;
        return;
    }
    bool ok = false;
    if (files_deletable(full)) {
        ok = (remove(full) == 0);
    }
    s.files_confirm = 0;
    s.files_protect = 0;
    files_scan();
    (void)ok;
}

static void files_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "文件管理");
    mp_utf8_draw_px(fb, 8, 21, s.files_path, 10, 234, 1);
    gfx_hline(fb, 8, 241, 32, 1);

    if (s.files_n == 0) {
        mp_utf8_draw_center_px(fb, 52, s.files_err ? "无法读取目录" : "空目录", 12, 1);
    } else {
        if (s.files_sel >= s.files_n) {
            s.files_sel = (uint8_t)(s.files_n - 1u);
        }
        uint16_t scroll = mp_ui_list_scroll(s.files_sel, s.files_n);
        for (uint8_t i = 0; i < MP_LIST_ROWS; i++) {
            uint16_t idx = (uint16_t)(scroll + i);
            if (idx >= s.files_n) {
                break;
            }
            int y = 38 + (int)i * 16;
            bool sel = (idx == s.files_sel);
            if (sel) {
                apps_rrect_fill(fb, 5, y - 2, 240, 15, 1);
            }
            int fg = sel ? 0 : 1;
            char line[APPS_NAME + 2];
            if (s.files_is_dir[idx]) {
                snprintf(line, sizeof(line), "%s/", s.files_names[idx]);
            } else {
                app_copy(line, sizeof(line), s.files_names[idx]);
            }
            mp_utf8_draw_px(fb, 9, y, line, 10, 226, fg);
        }
    }
    apps_hint(fb, "[◀▶]选 [○]进 [×]删 长按[◀]上级");

    if (s.files_confirm && s.files_n > 0 && s.files_sel < s.files_n) {
        apps_rrect_fill(fb, 26, 20, 198, 82, 0);
        apps_rrect_frame(fb, 28, 22, 194, 78, 1);
        apps_rrect_frame(fb, 29, 23, 192, 76, 1);
        mp_utf8_draw_center_px(fb, 28, s.files_protect ? "只读保护" : "删除文件?", 12, 1);
        mp_utf8_draw_center_px(fb, 46, s.files_names[s.files_sel], 10, 1);
        apps_dotted_hline(fb, 38, 211, 66);
        if (s.files_protect) {
            mp_utf8_draw_center_px(fb, 76, "[×]取消", 10, 1);
        } else {
            mp_utf8_draw_center_px(fb, 76, "[○]确认  [×]取消", 10, 1);
        }
    }
}

static bool files_key(uint8_t key, uint8_t ev)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG && key == KEY_MENU) {
        apps_exit_to_grid(MP_SCREEN_APP_FILES);
        return true;
    }
    if (s.files_confirm) {
        if (ev != KEY_EV_CLICK) {
            return true;
        }
        if (key == KEY_OK) {
            if (!s.files_protect) {
                files_delete_selected();
                mp_apps_commit();
            }
            return true;
        }
        if (key == KEY_MENU) {
            s.files_confirm = 0;
            s.files_protect = 0;
            mp_apps_commit();
            return true;
        }
        return true;
    }
    if (ev == KEY_EV_LONG) {
        if (key == KEY_PREV) {
            files_go_parent();
            mp_apps_commit();
            return true;
        }
        return false;
    }
    if (key == KEY_MENU) {
        if (s.files_n > 0 && s.files_sel < s.files_n) {
            s.files_protect = 0;
            s.files_confirm = 1;
            mp_apps_commit();
            return true;
        }
        apps_exit_to_grid(MP_SCREEN_APP_FILES);
        return true;
    }
    if (key == KEY_OK) {
        files_enter_selected();
        mp_apps_commit();
        return true;
    }
    if (s.files_n > 0 && (key == KEY_PREV || key == KEY_NEXT)) {
        int dir = (key == KEY_NEXT) ? 1 : -1;
        int v = (int)s.files_sel + dir;
        if (v < 0) {
            v = (int)s.files_n - 1;
        }
        if (v >= (int)s.files_n) {
            v = 0;
        }
        s.files_sel = (uint8_t)v;
        mp_apps_commit();
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 计算器（5x4 按钮网格；短按移动；长按 ○ 确认；长按 × 退出）
 * ------------------------------------------------------------------ */
static void calc_reset(void)
{
    s.calc_acc = 0;
    s.calc_op = 0;
    s.calc_err = 0;
    s.calc_fresh = 1;
    s.calc_len = 0;
    s.calc_dot = 0;
    app_copy(s.calc_disp, sizeof(s.calc_disp), "0");
}

static int64_t calc_parse(const char *t)
{
    int64_t ip = 0;
    int64_t fp = 0;
    int fd = 0;
    int dot = 0;
    for (const char *p = t; *p != '\0'; p++) {
        if (*p == '.') {
            dot = 1;
            continue;
        }
        if (*p < '0' || *p > '9') {
            continue;
        }
        if (!dot) {
            if (ip < 1000000) {
                ip = ip * 10 + (*p - '0');
            }
        } else if (fd < 3) {
            fp = fp * 10 + (*p - '0');
            fd++;
        }
    }
    while (fd < 3) {
        fp *= 10;
        fd++;
    }
    return ip * 1000 + fp;
}

static void calc_show_value(int64_t v)
{
    int neg = v < 0;
    uint64_t a = neg ? (uint64_t)(-v) : (uint64_t)v;
    uint64_t ip = a / 1000u;
    uint64_t fp = a % 1000u;
    char buf[32];
    char tmp[24];
    int n = 0;
    if (neg) {
        buf[n++] = '-';
    }
    int k = 0;
    if (ip == 0) {
        tmp[k++] = '0';
    }
    while (ip > 0 && k < 20) {
        tmp[k++] = (char)('0' + (int)(ip % 10u));
        ip /= 10u;
    }
    while (k > 0) {
        buf[n++] = tmp[--k];
    }
    if (fp != 0) {
        buf[n++] = '.';
        buf[n++] = (char)('0' + (int)(fp / 100u));
        buf[n++] = (char)('0' + (int)((fp / 10u) % 10u));
        buf[n++] = (char)('0' + (int)(fp % 10u));
        while (n > 0 && buf[n - 1] == '0') {
            n--;
        }
        if (n > 0 && buf[n - 1] == '.') {
            n--;
        }
    }
    if (n == 0) {
        buf[n++] = '0';
    }
    buf[n] = '\0';
    app_copy(s.calc_disp, sizeof(s.calc_disp), buf);
}

static void calc_set_error(void)
{
    s.calc_err = 1;
    s.calc_fresh = 1;
    s.calc_len = 0;
    s.calc_dot = 0;
    app_copy(s.calc_disp, sizeof(s.calc_disp), "错误");
}

static int64_t calc_apply(int64_t a, int64_t b, uint8_t op)
{
    switch (op) {
    case '+':
        return a + b;
    case '-':
        return a - b;
    case '*':
        if (a > 1000000000LL || a < -1000000000LL || b > 1000000000LL || b < -1000000000LL) {
            calc_set_error();
            return 0;
        }
        return (a * b) / 1000;
    case '/':
        if (b == 0) {
            calc_set_error();
            return 0;
        }
        return (a * 1000) / b;
    default:
        return b;
    }
}

static uint64_t calc_usqrt(uint64_t v)
{
    uint64_t r = 0;
    uint64_t b = 1ULL << 62;
    while (b > v) {
        b >>= 2;
    }
    while (b != 0) {
        if (v >= r + b) {
            v -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }
        b >>= 2;
    }
    return r;
}

static void calc_digit(char c)
{
    if (s.calc_err) {
        calc_reset();
    }
    if (s.calc_fresh) {
        s.calc_len = 0;
        s.calc_dot = 0;
        s.calc_fresh = 0;
    }
    int ints = 0;
    int frac = 0;
    bool dot = false;
    for (uint8_t i = 0; i < s.calc_len; i++) {
        if (s.calc_in[i] == '.') {
            dot = true;
        } else if (dot) {
            frac++;
        } else {
            ints++;
        }
    }
    if (c == '.') {
        if (s.calc_dot) {
            return;
        }
        if (s.calc_len == 0) {
            s.calc_in[0] = '0';
            s.calc_len = 1;
        }
        if (s.calc_len >= (uint8_t)(sizeof(s.calc_in) - 1)) {
            return;
        }
        s.calc_in[s.calc_len++] = '.';
        s.calc_in[s.calc_len] = '\0';
        s.calc_dot = 1;
        app_copy(s.calc_disp, sizeof(s.calc_disp), s.calc_in);
        return;
    }
    if (dot ? (frac >= 3) : (ints >= 6)) {
        return;
    }
    if (s.calc_len == 0) {
        s.calc_in[0] = c;
        s.calc_len = 1;
        s.calc_in[1] = '\0';
        if (c == '0') {
            s.calc_len = 1;
        }
        app_copy(s.calc_disp, sizeof(s.calc_disp), s.calc_in);
        return;
    }
    if (s.calc_len == 1 && s.calc_in[0] == '0' && !s.calc_dot) {
        s.calc_in[0] = c;
        s.calc_in[1] = '\0';
        app_copy(s.calc_disp, sizeof(s.calc_disp), s.calc_in);
        return;
    }
    if (s.calc_len >= (uint8_t)(sizeof(s.calc_in) - 1)) {
        return;
    }
    s.calc_in[s.calc_len++] = c;
    s.calc_in[s.calc_len] = '\0';
    app_copy(s.calc_disp, sizeof(s.calc_disp), s.calc_in);
}

static void calc_backspace(void)
{
    if (s.calc_err || s.calc_fresh) {
        calc_reset();
        return;
    }
    if (s.calc_len > 0) {
        s.calc_len--;
        s.calc_in[s.calc_len] = '\0';
    }
    s.calc_dot = 0;
    for (uint8_t i = 0; i < s.calc_len; i++) {
        if (s.calc_in[i] == '.') {
            s.calc_dot = 1;
        }
    }
    if (s.calc_len == 0) {
        app_copy(s.calc_disp, sizeof(s.calc_disp), "0");
    } else {
        app_copy(s.calc_disp, sizeof(s.calc_disp), s.calc_in);
    }
}

static void calc_operator(uint8_t op)
{
    if (s.calc_err) {
        return;
    }
    int64_t v = (s.calc_len > 0) ? calc_parse(s.calc_in) : s.calc_acc;
    if (s.calc_op != 0 && s.calc_len > 0) {
        s.calc_acc = calc_apply(s.calc_acc, v, s.calc_op);
        if (s.calc_err) {
            return;
        }
    } else if (s.calc_len > 0) {
        s.calc_acc = v;
    }
    s.calc_op = op;
    s.calc_fresh = 1;
    s.calc_len = 0;
    s.calc_dot = 0;
    calc_show_value(s.calc_acc);
}

static void calc_equal(void)
{
    if (s.calc_err) {
        return;
    }
    bool has = (s.calc_len > 0);
    int64_t v = has ? calc_parse(s.calc_in) : s.calc_acc;
    if (s.calc_op != 0) {
        s.calc_acc = calc_apply(s.calc_acc, v, s.calc_op);
        if (s.calc_err) {
            return;
        }
    } else if (has) {
        s.calc_acc = v;
    }
    s.calc_op = 0;
    s.calc_fresh = 1;
    s.calc_len = 0;
    s.calc_dot = 0;
    calc_show_value(s.calc_acc);
}

static void calc_sqrt(void)
{
    if (s.calc_err) {
        return;
    }
    int64_t v = (s.calc_len > 0) ? calc_parse(s.calc_in) : s.calc_acc;
    if (v < 0 || v > 9000000000000LL) {
        calc_set_error();
        return;
    }
    uint64_t rad = (uint64_t)v * 1000u;
    uint64_t r = calc_usqrt(rad);
    s.calc_acc = (int64_t)r;
    s.calc_op = 0;
    s.calc_fresh = 1;
    s.calc_len = 0;
    s.calc_dot = 0;
    calc_show_value(s.calc_acc);
}

static void calc_activate(uint8_t screen, uint8_t row, uint8_t col)
{
    const char *lbl = k_btn[row][col];
    char c0 = lbl[0];
    if (lbl[1] == '\0' && c0 >= '0' && c0 <= '9') {
        calc_digit(c0);
    } else if (lbl[1] == '\0' && c0 == '.') {
        calc_digit('.');
    } else if (strcmp(lbl, "C") == 0) {
        calc_reset();
    } else if (strcmp(lbl, "退") == 0) {
        calc_backspace();
    } else if (strcmp(lbl, "÷") == 0) {
        calc_operator('/');
    } else if (strcmp(lbl, "×") == 0) {
        calc_operator('*');
    } else if (strcmp(lbl, "-") == 0) {
        calc_operator('-');
    } else if (strcmp(lbl, "+") == 0) {
        calc_operator('+');
    } else if (strcmp(lbl, "√") == 0) {
        calc_sqrt();
    } else if (strcmp(lbl, "=") == 0) {
        calc_equal();
    } else if (strcmp(lbl, "退出") == 0) {
        apps_exit_to_grid(screen);
    }
}

static void calc_render(uint8_t *fb, const mp_ui_state_t *st)
{
    apps_status(fb, st, "计算器");
    apps_rrect_frame(fb, 8, 21, 234, 20, 1);
    int dw = mp_utf8_width_px(s.calc_disp, 16);
    int dx = 238 - dw;
    if (dx < 12) {
        dx = 12;
    }
    mp_utf8_draw_px(fb, dx, 23, s.calc_disp, 16, 226, 1);

    for (uint8_t r = 0; r < 4; r++) {
        for (uint8_t c = 0; c < 5; c++) {
            int x = 8 + (int)c * 47;
            int y = 44 + (int)r * 14;
            bool sel = (s.calc_row == r && s.calc_col == c);
            if (sel) {
                apps_rrect_fill(fb, x, y, 45, 12, 1);
            } else {
                apps_rrect_frame(fb, x, y, 45, 12, 1);
            }
            const char *lbl = k_btn[r][c];
            int lw = mp_utf8_width_px(lbl, 10);
            mp_utf8_draw_px(fb, x + (45 - lw) / 2, y + 1, lbl, 10, 43, sel ? 0 : 1);
        }
    }
    apps_hint(fb, "[◀▶]移 [○]上 [×]下 长按[○]确认");
}

static bool calc_key(uint8_t screen, uint8_t key, uint8_t ev)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (ev == KEY_EV_LONG && key == KEY_MENU) {
        apps_exit_to_grid(screen);
        return true;
    }
    if (key == KEY_OK) {
        if (ev == KEY_EV_CLICK) {
            s.calc_row = (uint8_t)((s.calc_row + 3u) % 4u);
            mp_apps_commit();
        } else {
            calc_activate(screen, s.calc_row, s.calc_col);
            mp_apps_commit();
        }
        return true;
    }
    if (key == KEY_MENU) {
        if (ev == KEY_EV_CLICK) {
            s.calc_row = (uint8_t)((s.calc_row + 1u) % 4u);
            mp_apps_commit();
            return true;
        }
        return false;
    }
    if ((key == KEY_PREV || key == KEY_NEXT) && ev == KEY_EV_CLICK) {
        if (key == KEY_PREV) {
            s.calc_col = (uint8_t)((s.calc_col + 4u) % 5u);
        } else {
            s.calc_col = (uint8_t)((s.calc_col + 1u) % 5u);
        }
        mp_apps_commit();
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ *
 * 对外接口
 * ------------------------------------------------------------------ */
void mp_apps_init(void)
{
    memset(&s, 0, sizeof(s));
    s.grid_sel = 0;
    s.cd_h = 0;
    s.cd_m = 1;
    s.cd_s = 0;
    s.cd_field = 0;
    s.cd_last_sec = 0xFFFFFFFFu;
    s.st_last_sec = 0xFFFFFFFFu;
    s.clk_last_sec = 0xFFu;
    s.files_path[0] = '/';
    s.files_path[1] = '\0';
    calc_reset();
}

bool mp_apps_is_app_screen(uint8_t screen)
{
    return screen >= (uint8_t)MP_SCREEN_APPS_GRID && screen <= (uint8_t)MP_SCREEN_APP_MEMO;
}

void mp_apps_enter(uint8_t screen)
{
    switch (screen) {
    case MP_SCREEN_APPS_GRID:
        break;
    case MP_SCREEN_APP_CALENDAR: {
        app_time_t t;
        app_time_safe(&t);
        s.cal_year = (int16_t)t.year;
        s.cal_month = (uint8_t)t.month;
        s.cal_valid = 1;
        break;
    }
    case MP_SCREEN_APP_CLOCK:
        s.clk_last_sec = 0xFFu;
        break;
    case MP_SCREEN_APP_COUNTDOWN:
        if (!s.cd_running && !s.cd_ringing && s.cd_left_ms == 0 && s.cd_h == 0 && s.cd_m == 0 &&
            s.cd_s == 0) {
            s.cd_m = 1;
        }
        s.cd_last_sec = 0xFFFFFFFFu;
        break;
    case MP_SCREEN_APP_FILES:
        app_copy(s.files_path, sizeof(s.files_path), "/");
        files_scan();
        break;
    case MP_SCREEN_APP_CALC:
        s.calc_row = 0;
        s.calc_col = 0;
        calc_reset();
        break;
    case MP_SCREEN_APP_STOPWATCH:
        s.st_disp_ms = s.st_accum_ms;
        s.st_last_sec = 0xFFFFFFFFu;
        break;
    case MP_SCREEN_APP_COUNTDAY:
        cd_scan();
        break;
    case MP_SCREEN_APP_MEMO:
        memo_scan();
        s.memo_sel = 0;
        s.memo_view = 0;
        break;
    default:
        break;
    }
    if (screen != MP_SCREEN_APP_COUNTDOWN) {
        apps_stop_ring();
    }
}

void mp_apps_render(uint8_t *fb, const mp_ui_state_t *st)
{
    if (fb == NULL || st == NULL) {
        return;
    }
    switch (st->screen) {
    case MP_SCREEN_APPS_GRID:
        grid_render(fb, st);
        break;
    case MP_SCREEN_APP_CALENDAR:
        calendar_render(fb, st);
        break;
    case MP_SCREEN_APP_CLOCK:
        clock_render(fb, st);
        break;
    case MP_SCREEN_APP_COUNTDOWN:
        countdown_render(fb, st);
        break;
    case MP_SCREEN_APP_FILES:
        files_render(fb, st);
        break;
    case MP_SCREEN_APP_CALC:
        calc_render(fb, st);
        break;
    case MP_SCREEN_APP_STOPWATCH:
        stopwatch_render(fb, st);
        break;
    case MP_SCREEN_APP_COUNTDAY:
        countday_render(fb, st);
        break;
    case MP_SCREEN_APP_MEMO:
        memo_render(fb, st);
        break;
    default:
        break;
    }
}

bool mp_apps_key(uint8_t screen, uint8_t key, uint8_t ev, uint32_t now)
{
    if (!mp_apps_is_app_screen(screen)) {
        return false;
    }
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    if (key == KEY_NEXT && ev == KEY_EV_LONG) {
        return false; /* 长按 ▶ 交给全局按键分发 */
    }
    if (key == KEY_MENU && ev == KEY_EV_LONG) {
        if (screen == MP_SCREEN_APPS_GRID) {
            mp_apps_nav(MP_SCREEN_HOME);
        } else {
            apps_exit_to_grid(screen);
        }
        return true;
    }
    switch (screen) {
    case MP_SCREEN_APPS_GRID:
        return grid_key(key, ev);
    case MP_SCREEN_APP_CALENDAR:
        return calendar_key(key, ev);
    case MP_SCREEN_APP_CLOCK:
        return clock_key(key, ev, now);
    case MP_SCREEN_APP_COUNTDOWN:
        return countdown_key(key, ev, now);
    case MP_SCREEN_APP_FILES:
        return files_key(key, ev);
    case MP_SCREEN_APP_CALC:
        return calc_key(screen, key, ev);
    case MP_SCREEN_APP_STOPWATCH:
        return stopwatch_key(key, ev, now);
    case MP_SCREEN_APP_COUNTDAY:
        return countday_key(key, ev);
    case MP_SCREEN_APP_MEMO:
        return memo_key(key, ev);
    default:
        return false;
    }
}

void mp_apps_tick(uint32_t now, uint8_t screen)
{
    if (s.cd_running) {
        uint32_t el = now - s.cd_last_ms;
        s.cd_last_ms = now;
        if (el >= s.cd_left_ms) {
            s.cd_left_ms = 0;
            s.cd_running = 0;
            s.cd_ringing = 1;
            mp_audio_beep(true);
            if (screen == MP_SCREEN_APP_COUNTDOWN) {
                s.cd_last_sec = 0xFFFFFFFFu;
                mp_apps_commit();
            }
        } else {
            s.cd_left_ms -= el;
            if (screen == MP_SCREEN_APP_COUNTDOWN) {
                uint32_t sec = cd_left_secs();
                if (sec != s.cd_last_sec) {
                    s.cd_last_sec = sec;
                    mp_apps_commit();
                }
            }
        }
    }
    if (s.st_running) {
        s.st_disp_ms = s.st_accum_ms + (now - s.st_last_ms);
        if (screen == MP_SCREEN_APP_STOPWATCH) {
            uint32_t sec = s.st_disp_ms / 1000u;
            if (sec != s.st_last_sec) {
                s.st_last_sec = sec;
                mp_apps_commit();
            }
        }
    }
    if (screen == MP_SCREEN_APP_CLOCK) {
        app_time_t t;
        if (app_time_now(&t) && t.sec != s.clk_last_sec) {
            s.clk_last_sec = (uint8_t)t.sec;
            mp_apps_commit();
        }
    }
}

uint32_t mp_apps_next_wait(uint32_t now, uint8_t screen)
{
    (void)now;
    uint32_t w = 0;
    if (screen == MP_SCREEN_APP_CLOCK) {
        w = 1000u;
    }
    if (screen == MP_SCREEN_APP_STOPWATCH && s.st_running) {
        if (w == 0 || 1000u < w) {
            w = 1000u;
        }
    }
    if (s.cd_running) {
        if (screen == MP_SCREEN_APP_COUNTDOWN && (w == 0 || 1000u < w)) {
            w = 1000u;             /* 运行中每秒刷新一次显示 */
        }
        uint32_t rem = s.cd_left_ms;
        if (rem < 20u) {
            rem = 20u;
        }
        if (w == 0 || rem < w) {
            w = rem;               /* 无论在哪个页面，到点都要响铃 */
        }
    }
    return w;
}

bool mp_apps_take_flash(void)
{
    bool f = s.flash != 0;
    s.flash = 0;
    return f;
}
