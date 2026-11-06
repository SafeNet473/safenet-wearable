/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BAP_I2S_MIC_H
#define BAP_I2S_MIC_H
#include <stdint.h>
int i2s_mic_init(void);
void i2s_mic_frame(int16_t pcm[160]);
#endif
