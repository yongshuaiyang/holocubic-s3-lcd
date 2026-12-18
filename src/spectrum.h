#pragma once

#include <stdint.h>

enum { FFT_SIZE = 1024, SPECTRUM_BANDS = 12 };

// 预先计算 Hann 窗和 FFT 的旋转因子。采样开始前调用一次。
void spectrum_init(void);

// 输入 I2S 左声道原始数据，输出各频段的峰值幅度。返回最强频点的编号 k。
// 使用固定工作区，当前只由采集任务调用。
int spectrum_analyze(const int32_t raw[FFT_SIZE], float bands[SPECTRUM_BANDS]);
