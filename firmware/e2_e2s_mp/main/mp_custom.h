#pragma once
/* mp_custom.h — 定制四合一核心模块（四卡片桌面 / 原版手感背单词 / 静态省电音乐 / 10槽壁纸 / 5款时钟表盘）。
 *
 * 与模拟器 sim_os.js 1:1 对齐：
 *   - 主桌面：四卡片【单词】【小说】【音乐】【设置】
 *   - 背单词：看英想中 / 看中想英强反白区分 + 胶囊键发音 + 左右翻例句 + 点○/×揭晓解释 + 长按○/×改判 + 长按左键退出
 *   - 小说：10/12/14px 三档点阵字号 + ◀/▶ 上一页/下一页 / ○ 短按增大字号、长按书籍信息 / × 缩小字号 / ▭ 退出
 *   - 音乐：SD 卡曲库（.wav/.ima）+ 省电黑胶界面（进度条每 5 秒局刷；◀ 后退 3s / ▶ 快进 5s）
 *   - 锁屏：10 个空壁纸槽（无内置图）+ 5 款时钟表盘（极简大字 / 壁纸悬浮卡 / 复古电子表 / 国风书斋历 / 极客仪表盘）
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mp_ui.h"

/* ---------------- 定制界面状态（驻留 .bss，不占主任务栈） ---------------- */
typedef struct {
    /* 主桌面四卡片：0=单词 1=小说 2=音乐 3=设置 */
    uint8_t home_sel;

    /* 10 槽壁纸与 5 款时钟表盘 */
    uint8_t wp_preview_slot;     /* 0..2 */
    uint8_t clock_preview_style; /* 0..4 */
    uint8_t lock_show_time;      /* 锁屏下短按右键 -> 1 显示时间，超时或再按回壁纸 */
    uint32_t lock_time_until_ms; /* 自动切回壁纸的截止时间 */

    /* 背单词状态 */
    uint8_t vocab_book_sel;      /* 0..N-1=SD/原厂词书, N=生词本占位 */
    uint8_t vocab_cur_book;
    uint8_t vocab_queue[32];     /* 动态词索引：0x80 | 词书内下标 */
    uint8_t vocab_queue_len;
    uint8_t vocab_queue_init;
    uint8_t vocab_queue_pos;
    uint8_t vocab_sub_page;      /* 0=主词卡, 1=例句1, 2=例句2 */
    uint8_t vocab_answered;      /* 0=未作答, 1=已揭晓答案 */
    uint8_t vocab_choice;        /* 0=none, 1=known, 2=wrong */
    uint8_t vocab_edited;        /* 0=初判, 1=长按改为认识, 2=长按改为不认识 */
    uint16_t vocab_known_cnt;
    uint16_t vocab_wrong_cnt;

    /* 音乐播放器状态（进度条每 5 秒局刷） */
    uint8_t music_sel;
    uint8_t music_idx;
    uint8_t music_playing;
    uint8_t music_volume;        /* 0..100, 5% 步进 */
    uint8_t music_mode;          /* 0=列表循环 1=单曲循环 2=随机播放 */
    uint32_t music_pos_ms;       /* 当前曲目进度（暂停/恢复用） */
    uint32_t music_total_ms;     /* 当前曲目总时长 */

    /* 锁屏前所在屏幕，用于长按右键解锁精准恢复 */
    uint8_t lock_prev_screen;
} mp_custom_state_t;

extern mp_custom_state_t mp_custom;

void mp_custom_init(void);
void mp_custom_rescan_media(void);

/* 5 款时间样式名称与壁纸槽名称 */
const char *mp_custom_clock_name(uint8_t style);
const char *mp_custom_font_label(uint8_t px);

/* 单词会话操作 */
bool mp_custom_vocab_start(uint8_t book_sel);
void mp_custom_vocab_commit_next(void);
uint8_t mp_custom_vocab_book_count(void);
const char *mp_custom_vocab_current_word(void);

/* 音乐曲目信息、播放与删除 */
uint8_t mp_custom_music_count(void);
void mp_custom_music_play_idx(uint8_t idx);
void mp_custom_music_play_idx_at(uint8_t idx, uint32_t start_ms);
bool mp_custom_music_delete_idx(uint8_t idx);
bool mp_custom_vocab_delete_idx(uint8_t book_sel);

/* 渲染器（全部纯 C，写入 250x122 1bpp 逻辑帧 fb） */
void mp_custom_render_home(uint8_t *fb, const mp_ui_state_t *st, uint16_t book_count);
void mp_custom_render_vocab_books(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_vocab_study(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_vocab_summary(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_music_list(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_music_play(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_wp_setting(uint8_t *fb, const mp_ui_state_t *st,
                                 const uint8_t *slot_img, bool slot_valid);
void mp_custom_render_clock_setting(uint8_t *fb, const mp_ui_state_t *st,
                                    const uint8_t *wp_img, bool wp_valid);
void mp_custom_render_lock(uint8_t *fb, const mp_ui_state_t *st,
                           const uint8_t *wp_img, bool wp_valid);

/* 安全只读探测原厂槽与 /sdcard/bk（BLE 0x60..0x62，绝不写入任何字节） */
int mp_custom_ble_probe(uint8_t op, const uint8_t *data, uint8_t len,
                        uint8_t *resp, uint16_t resp_cap, uint16_t *resp_len);
