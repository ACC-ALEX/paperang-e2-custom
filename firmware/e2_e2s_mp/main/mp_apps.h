/* mp_apps.h — 应用网格与内置小工具（日历/时钟/倒计时/文件管理/计算器/秒表/倒数日/备忘录）。
 *
 * 本模块只负责自己的状态、渲染与按键；与 mp_app 的交互通过以下回调：
 *   mp_apps_commit()      —— 请求提交当前帧（mp_app.c 实现）
 *   mp_apps_nav(screen)   —— 切换到指定 mp_screen_t（mp_app.c 实现）
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "mp_ui.h"

void mp_apps_init(void);

/* 切入某个应用屏（由 go_screen 调用，完成该应用的一次性初始化）。 */
void mp_apps_enter(uint8_t screen);

/* 是否为应用模块负责的屏幕（网格 + 8 个应用屏）。 */
bool mp_apps_is_app_screen(uint8_t screen);

void mp_apps_render(uint8_t *fb, const mp_ui_state_t *st);

/* 处理按键；返回 true 表示已消费。RIGHT 长按不被应用消费（返回 false）。 */
bool mp_apps_key(uint8_t screen, uint8_t key, uint8_t ev, uint32_t now);

void mp_apps_tick(uint32_t now, uint8_t screen);

/* 下一次需要唤醒的等待时间（0 = 无额外要求）。 */
uint32_t mp_apps_next_wait(uint32_t now, uint8_t screen);

/* 取走“需要黑屏全刷一次”的标志。 */
bool mp_apps_take_flash(void);

/* 由 mp_app.c 提供。 */
void mp_apps_commit(void);
void mp_apps_nav(uint8_t screen);
/* 时钟 App 的“按 ○ 同步时间”：检查蓝牙状态、发对时请求或弹窗。 */
void mp_apps_request_time_sync(void);
