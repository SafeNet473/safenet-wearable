/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BAP_I2S_SPEAKER_H
#define BAP_I2S_SPEAKER_H
#include <stdint.h>
int i2s_speaker_init(void);
void i2s_speaker_frame(const int16_t pcm[160]);
void i2s_speaker_clear(void);
#endif
