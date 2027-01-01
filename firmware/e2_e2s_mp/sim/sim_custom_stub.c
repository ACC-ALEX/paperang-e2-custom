/* sim_custom_stub.c — 模拟器主机侧桩。
 *
 * sim 以真实 mp_custom.c 渲染自定义四合一界面（桌面/单词/音乐/壁纸/表盘/锁屏），
 * 这里仅提供其 ESP-IDF 依赖的最小替代：设置全局量、音频与词书进度存储。
 */
#include "mp_apps.h"
#include "mp_custom.h"
#include "mp_store.h"

mp_settings_t mp_settings;

bool mp_audio_play_wav_at(const char *path, bool loop, uint32_t start_ms)
{
    (void)path; (void)loop; (void)start_ms;
    return false;
}

bool mp_audio_probe_duration(const char *path, uint32_t *total_ms)
{
    (void)path;
    if (total_ms) *total_ms = 0;
    return false;
}

void mp_audio_stop(void)
{
}

void mp_audio_set_volume(uint8_t vol_0_100)
{
    (void)vol_0_100;
}

int mp_store_vocab_load(uint32_t key, uint32_t *known, uint32_t *wrong)
{
    (void)key;
    if (known) *known = 0;
    if (wrong) *wrong = 0;
    return -1;
}

int mp_store_vocab_save(uint32_t key, uint32_t known, uint32_t wrong)
{
    (void)key; (void)known; (void)wrong;
    return 0;
}

void mp_store_vocab_clear(uint32_t key)
{
    (void)key;
}

/* mp_app.c 在目标固件里提供这两个回调；sim 只渲染，不做页面切换。 */
void mp_apps_commit(void)
{
}

void mp_apps_nav(uint8_t screen)
{
    (void)screen;
}

void mp_apps_request_time_sync(void)
{
}

bool mp_audio_beep(bool loop)
{
    (void)loop;
    return false;
}
