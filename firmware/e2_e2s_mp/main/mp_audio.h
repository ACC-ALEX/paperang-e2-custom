#pragma once
/* mp_audio.h — Paperang E2 实机 ES8311 + I2S + 功放 PA 音频驱动。
 *
 * 硬件引脚（实机原厂 paperang_e2 固件反汇编 100% 确认）：
 *   - I2C0 (与 E2S 背光 AW2023 共用总线): SDA=GPIO35, SCL=GPIO18, ES8311 7-bit addr=0x18
 *   - I2S0: MCLK=GPIO21, BCLK=GPIO17, WS=GPIO33, DOUT=GPIO38, DIN=-1 (MCLK=256*fs)
 *   - Speaker PA_EN: GPIO37 (高电平开功放，空闲拉低省电)
 */
#include <stdbool.h>
#include <stdint.h>

/* 懒初始化音频子系统（安全可重复调用；硬件不存在时静默降级不崩溃） */
bool mp_audio_init(void);

/* 播放 SD 卡 16-bit PCM WAV 文件（非阻塞，后台任务播放） */
bool mp_audio_play_wav(const char *path, bool loop);

/* 从 start_ms 处开始播放（IMA4 从头解码并丢弃前段；WAV 直接定位） */
bool mp_audio_play_wav_at(const char *path, bool loop, uint32_t start_ms);

/* 探测音频总时长（ms）；支持 IMA4 与 16-bit PCM WAV。 */
bool mp_audio_probe_duration(const char *path, uint32_t *total_ms);

/* 读取当前播放进度（ms）；返回是否有已知总时长。 */
bool mp_audio_get_progress(uint32_t *pos_ms, uint32_t *total_ms);

/* 当前音量 0..100 */
uint8_t mp_audio_get_volume(void);

/* 单词发音：优先尝试 /sdcard/vocab_audio/<word>.wav，否则播清脆双音提示音 */
void mp_audio_play_word(const char *word);

/* 倒计时/闹钟提示音（loop=true 时持续响铃直到 mp_audio_stop；音量随全局音量） */
void mp_audio_beep(bool loop);

/* 暂停 / 停止（立刻关 PA_EN 功放并释放 PM 锁，零待机耗电） */
void mp_audio_stop(void);

/* 设置音量 0..100 */
void mp_audio_set_volume(uint8_t vol_0_100);

/* 查询当前是否正在播放 */
bool mp_audio_is_playing(void);

/* 深睡前彻底关闭功放与 I2S */
void mp_audio_shutdown(void);
