#include "spectrum.h"

#include <math.h>

// 大数组留在静态存储区，避免占满 FreeRTOS 任务栈。
static float re[FFT_SIZE], im[FFT_SIZE];
static float window[FFT_SIZE];
static float tw_re[FFT_SIZE / 2], tw_im[FFT_SIZE / 2];

void spectrum_init(void)
{
    const float step = 2.0f * 3.14159265f / FFT_SIZE;
    for (int i = 0; i < FFT_SIZE; ++i) {
        window[i] = 0.5f - 0.5f * cosf(step * i);
    }
    for (int k = 0; k < FFT_SIZE / 2; ++k) {
        tw_re[k] = cosf(step * k);
        tw_im[k] = -sinf(step * k);
    }
}

// 基 2 快速傅里叶变换。输入是实数，开始时所有虚部都为 0。
static void fft(void)
{
    // 按二进制位倒序重排实数输入。
    int j = 0;
    for (int i = 1; i < FFT_SIZE; ++i) {
        int bit = FFT_SIZE / 2;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            float tmp = re[i];
            re[i] = re[j];
            re[j] = tmp;
        }
    }

    // 每轮把两组短序列的结果合并，长度从 2 逐次翻倍到 1024。
    for (int len = 2; len <= FFT_SIZE; len *= 2) {
        int half = len / 2;
        int stride = FFT_SIZE / len;
        for (int base = 0; base < FFT_SIZE; base += len) {
            for (int i = 0; i < half; ++i) {
                int a = base + i;
                int b = a + half;
                int k = i * stride;
                float xr = re[b] * tw_re[k] - im[b] * tw_im[k];
                float xi = re[b] * tw_im[k] + im[b] * tw_re[k];
                re[b] = re[a] - xr;
                im[b] = im[a] - xi;
                re[a] += xr;
                im[a] += xi;
            }
        }
    }
}

int spectrum_analyze(const int32_t raw[FFT_SIZE], float bands[SPECTRUM_BANDS])
{
    // 1. 取出有符号 24 位样本，减去本帧均值，再加窗减轻频谱泄漏。
    int64_t sum = 0;
    for (int i = 0; i < FFT_SIZE; ++i) {
        sum += raw[i] >> 8;
    }
    float mean = (float)sum / FFT_SIZE;
    for (int i = 0; i < FFT_SIZE; ++i) {
        re[i] = ((raw[i] >> 8) - mean) * window[i];
        im[i] = 0.0f;
    }

    // 2. 把时域采样转换成各个频点的复数结果。
    fft();

    // 3. 32 kHz 下每个频点间隔 31.25 Hz。按左闭右开区间分组，低频分得更细。
    // 例如第 6 根柱子覆盖 k = 22 到 35，1000 Hz 对应 k = 32。
    static const int edge[SPECTRUM_BANDS + 1] = {
        2, 4, 6, 10, 14, 22, 36, 56, 90, 144, 224, 352, FFT_SIZE / 2
    };
    int peak_bin = 0;
    float peak_power = 0.0f;
    for (int b = 0; b < SPECTRUM_BANDS; ++b) {
        float best = 0.0f;
        for (int k = edge[b]; k < edge[b + 1]; ++k) {
            float power = re[k] * re[k] + im[k] * im[k];
            if (power > best) best = power;
            if (power > peak_power) {
                peak_power = power;
                peak_bin = k;
            }
        }
        // 单边幅度乘 2，补偿周期 Hann 窗的平均增益再乘 2。
        bands[b] = sqrtf(best) * (4.0f / FFT_SIZE);
    }
    return peak_bin;
}
