/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BAP_I2S_MIC_H
#define BAP_I2S_MIC_H
#include <stdint.h>
#include <stdbool.h>
int i2s_mic_init(void);
/* Power the whole duplex path up or down: I2S, the PWM1 bit/word clocks and the
 * HF clock request. resume() initializes on first use and returns once audio
 * is running (or failed); suspend() returns once it has stopped. Not
 * reference-counted: the app does that (wearable_voice/src/main.c). */
int duplex_audio_resume(void);
void duplex_audio_suspend(void);
unsigned int duplex_audio_suspends(void);
void i2s_mic_frame(int16_t pcm[160]);
bool i2s_mic_frame_wait(int16_t pcm[160], uint32_t timeout_ms);
#endif
