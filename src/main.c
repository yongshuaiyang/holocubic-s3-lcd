#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "spectrum.h"

enum { WIDTH = 240, HEIGHT = 240, ROWS = 40 };
static esp_lcd_panel_io_handle_t io;
static esp_lcd_panel_handle_t panel;
static DMA_ATTR uint8_t pixels[WIDTH * ROWS * 2];  // RGB565 每个像素 2 字节

static void lcd_init(void)
{
    // 1. SPI 总线。GPIO41 提供时钟，GPIO42 发送命令、参数和像素。
    spi_bus_config_t bus = {
        .sclk_io_num = GPIO_NUM_41,
        .mosi_io_num = GPIO_NUM_42,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = sizeof(pixels),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    // 2. 屏幕接口。D/C 为 0 表示命令，为 1 表示参数或像素。
    esp_lcd_panel_io_spi_config_t config = {
        .cs_gpio_num = -1,  // 这块 25.4 mm 小板的屏幕始终被选中
        .dc_gpio_num = GPIO_NUM_40,
        .spi_mode = 3,
        .pclk_hz = 40 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .trans_queue_depth = 1,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &config, &io));

    // 3. ST7789 控制器。按这块面板的接线设定颜色顺序和棱镜镜像。
    esp_lcd_panel_dev_config_t screen = {
        .reset_gpio_num = GPIO_NUM_45,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &screen, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    vTaskDelay(pdMS_TO_TICKS(150));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    vTaskDelay(pdMS_TO_TICKS(30));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
}

// (x, y) 为左上角，w 和 h 为矩形的宽和高，单位是像素。
static void lcd_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    assert(x >= 0 && w > 0 && w <= WIDTH - x);
    assert(y >= 0 && h > 0 && h <= HEIGHT - y);

    // 整个矩形颜色相同，只准备一条最多 ROWS 行的像素数据。
    int buffer_rows = h < ROWS ? h : ROWS;
    for (int i = 0; i < w * buffer_rows; ++i) {
        pixels[2 * i] = color >> 8;
        pixels[2 * i + 1] = color & 0xFF;
    }

    // 右、下边界不计入绘制区域。最后一条可能不足 ROWS 行。
    for (int row = 0; row < h; row += ROWS) {
        int lines = h - row < ROWS ? h - row : ROWS;
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(
            panel, x, y + row, x + w, y + row + lines, pixels));
    }
    // 等最后一块 DMA 传完才能改写 pixels。-1 表示不发送额外命令。
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, -1, NULL, 0));
}

static void lcd_benchmark(void)
{
    const uint16_t colors[] = {0xF800, 0x07E0, 0x001F, 0xFFFF};
    const char *names[] = {"RED", "GREEN", "BLUE", "WHITE"};
    while (true) {
        for (int i = 0; i < 4; ++i) {
            int64_t start_us = esp_timer_get_time();
            lcd_fill_rect(0, 0, WIDTH, HEIGHT, colors[i]);
            int64_t full_us = esp_timer_get_time() - start_us;

            ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_46, 0));
            vTaskDelay(pdMS_TO_TICKS(1000));

            // 只更新中央 80 x 60 的黑色矩形，外围保留原色。
            start_us = esp_timer_get_time();
            lcd_fill_rect(80, 90, 80, 60, 0x0000);
            int64_t rect_us = esp_timer_get_time() - start_us;

            ESP_LOGI("LCD", "%s  RGB565=0x%04X  full=%" PRId64 " us  rect=%" PRId64 " us",
                     names[i], (unsigned)colors[i], full_us, rect_us);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

enum { BAR_COUNT = SPECTRUM_BANDS, BAR_WIDTH = 14, BASE_Y = 220, FRAME_MS = 40 };

// 两个波叠加生成模拟高度，范围为 12～204 像素。暂时没有采集声音。
static int demo_height(int i, int frame)
{
    float t = frame * (2.0f * 3.1415926f / 200.0f);
    return 108 + (int)(60.0f * sinf(5 * t - 0.7f * i)
                     + 36.0f * sinf(9 * t + 1.9f * i));
}

// 屏幕的 y 坐标向下增大。柱底固定，柱顶的 y 坐标为 BASE_Y - 高度。
static void update_bar(int i, int old_h, int new_h)
{
    static const uint16_t colors[BAR_COUNT] = {
        0x1796, 0x0F7B, 0x169F, 0x2D3F, 0x63DF, 0x92FF,
        0xBABE, 0xE299, 0xFAD0, 0xFBAA, 0xFD06, 0xFECB
    };
    int x = 14 + i * 18;  // 左右各留 14 像素，柱间距 4 像素

    if (new_h > old_h) {
        lcd_fill_rect(x, BASE_Y - new_h, BAR_WIDTH, new_h - old_h, colors[i]);
    } else if (new_h < old_h) {
        lcd_fill_rect(x, BASE_Y - old_h, BAR_WIDTH, old_h - new_h, 0x0000);
    }
    // 高度相同时不发送数据，也避免绘制高度为 0 的矩形。
}

enum { MIC_RATE = 32000, MIC_BLOCK = 320 };  // 每秒 32000 个采样点，每块 10 ms

static i2s_chan_handle_t mic_init(void)
{
    // ESP32-S3 提供时钟。只需要接收通道 RX，不需要发送通道 TX。
    i2s_chan_handle_t rx;
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_frame_num = MIC_BLOCK;
    ESP_ERROR_CHECK(i2s_new_channel(&channel, NULL, &rx));

    // 每帧有左右两个 32 位时隙。板上 ICS-43434 的 LR 接地，只取左声道。
    i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GPIO_NUM_21,  // 位时钟 SCK
            .ws = GPIO_NUM_47,    // 声道选择 WS
            .dout = I2S_GPIO_UNUSED,
            .din = GPIO_NUM_48,   // 麦克风数据 SD
        },
    };
    config.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &config));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));
    return rx;
}

enum { METER_LEVELS = 20, NOISE_P2P = 40000, FULL_P2P = 1500000 };

// 根据宿舍实测的峰峰值估算相对音量。开平方让较小的说话声也有明显高度。
static int volume_level(int32_t p2p)
{
    if (p2p <= NOISE_P2P) return 0;
    if (p2p >= FULL_P2P) return METER_LEVELS;

    float ratio = (float)(p2p - NOISE_P2P) / (FULL_P2P - NOISE_P2P);
    return (int)(sqrtf(ratio) * METER_LEVELS);
}

// 第 0 格在最下方，亮起时从青绿过渡到黄、红，熄灭时保留暗色底格。
static void draw_meter_segment(int i, bool on)
{
    static const uint16_t colors[METER_LEVELS] = {
        0x05D6, 0x0636, 0x0694, 0x06D2, 0x0F0F,
        0x274E, 0x476C, 0x6F8A, 0x97A8, 0xB7A6,
        0xDF86, 0xF766, 0xFEE6, 0xFE26, 0xFD45,
        0xFC84, 0xFBA5, 0xFAE6, 0xFA28, 0xF98B
    };
    int y = BASE_Y - 9 - i * 10;
    lcd_fill_rect((WIDTH - 80) / 2, y, 80, 8, on ? colors[i] : 0x10C4);
}

// I2S 驱动按需拼接 DMA 数据块，填满本次要求的字节数。
static bool mic_read(i2s_chan_handle_t rx, int32_t *raw, size_t bytes)
{
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(rx, raw, bytes, &bytes_read, 1000);
    if (err == ESP_OK && bytes_read == bytes) return true;

    ESP_LOGE("MIC", "read=%s  bytes=%zu/%zu", esp_err_to_name(err), bytes_read, bytes);
    ESP_ERROR_CHECK(i2s_channel_disable(rx));
    ESP_ERROR_CHECK(i2s_del_channel(rx));
    return false;
}

static void mic_test(bool show_bar)
{
    if (show_bar) {
        for (int i = 0; i < METER_LEVELS; ++i) {
            draw_meter_segment(i, false);
        }
    }

    int level = 0;
    int frames = 0;
    int32_t peak = 0;
    const int blocks = show_bar ? 4 : 20;  // 音量柱每 40 ms 更新，原串口实验每 200 ms 统计
    i2s_chan_handle_t rx = mic_init();
    static int32_t raw[MIC_BLOCK];
    ESP_LOGI("MIC", "I2S RX  %d Hz  left  BCLK=21 WS=47 DIN=48", MIC_RATE);

    while (true) {
        int32_t min_sample = INT32_MAX;
        int32_t max_sample = INT32_MIN;
        // 等待数据时任务会阻塞，无需另外延时。
        for (int block = 0; block < blocks; ++block) {
            if (!mic_read(rx, raw, sizeof(raw))) return;
            for (int i = 0; i < MIC_BLOCK; ++i) {
                // 有效数据在高 24 位。保留符号，丢掉低 8 位。
                int32_t sample = raw[i] >> 8;
                if (sample < min_sample) min_sample = sample;
                if (sample > max_sample) max_sample = sample;
            }
        }
        int32_t p2p = max_sample - min_sample;
        if (!show_bar) {
            ESP_LOGI("MIC", "min=%" PRId32 "  max=%" PRId32 "  p2p=%" PRId32,
                     min_sample, max_sample, p2p);
            continue;
        }

        // 上升时直接补齐，下降时每帧只熄灭一格，方便看清拍手等短促声音。
        int target = volume_level(p2p);
        while (level < target) {
            draw_meter_segment(level, true);
            ++level;
        }
        if (level > target) {
            --level;
            draw_meter_segment(level, false);
        }

        // 每 5 帧打印一次，保留这 200 ms 内最大的单帧峰峰值。
        if (p2p > peak) peak = p2p;
        ++frames;
        if (frames == 5) {
            ESP_LOGI("MIC_BAR", "p2p_max=%" PRId32 "  level_now=%d/%d",
                     peak, level, METER_LEVELS);
            peak = 0;
            frames = 0;
        }
    }
}

// 真实频谱模式。每帧 1024 个采样点，对应 32 ms，不额外延时。
static void mic_spectrum(void)
{
    static int32_t raw[FFT_SIZE];
    float bands[BAR_COUNT];
    int old_height[BAR_COUNT] = {0};
    int frames = 0;
    const float floor_amp = 2000.0f;  // 每个频段的幅度门限，和音量柱的峰峰值不同

    spectrum_init();
    i2s_chan_handle_t rx = mic_init();
    ESP_LOGI("FFT", "rate=%d Hz  N=%d  bars=%d", MIC_RATE, FFT_SIZE, BAR_COUNT);
    while (mic_read(rx, raw, sizeof(raw))) {
        int64_t start = esp_timer_get_time();
        int k = spectrum_analyze(raw, bands);
        int64_t analyzed = esp_timer_get_time();

        int strongest = 0;
        for (int i = 0; i < BAR_COUNT; ++i) {
            if (bands[i] > bands[strongest]) strongest = i;

            // 幅度每放大 10 倍，多亮 100 像素。安静时保留 3 像素的彩色底线。
            int h = 3;
            if (bands[i] > floor_amp) {
                h += (int)(100.0f * log10f(bands[i] / floor_amp));
                if (h > 203) h = 203;
            }
            // 变响时立刻升高，回落时每帧最多下降 14 像素。
            if (h < old_height[i] - 14) h = old_height[i] - 14;
            update_bar(i, old_height[i], h);
            old_height[i] = h;
        }

        if (++frames == 8) {
            int64_t drawn = esp_timer_get_time();
            int freq = (k * MIC_RATE + FFT_SIZE / 2) / FFT_SIZE;
            int amp = (int)bands[strongest];
            if (bands[strongest] > floor_amp) {
                ESP_LOGI("FFT", "peak=%d Hz  bin=%d  bar=%d  amp=%d  fft=%" PRId64
                         " us  lcd=%" PRId64 " us",
                         freq, k, strongest + 1, amp, analyzed - start, drawn - analyzed);
            } else {
                ESP_LOGI("FFT", "quiet  amp=%d", amp);
            }
            frames = 0;
        }
    }
}

void app_main(void)
{
    // 暂时关背光，避免初始化时看到随机图案。
    ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_46));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_46, 1));
    ESP_ERROR_CHECK(gpio_set_direction(GPIO_NUM_46, GPIO_MODE_OUTPUT));
    // MIC_SPECTRUM 看真实频谱，MIC_BAR 看音量，MIC_TEST 只看串口，SPECTRUM_DEMO 看模拟动画，LCD_BENCHMARK 测速。
    enum { MIC_TEST, MIC_BAR, MIC_SPECTRUM, SPECTRUM_DEMO, LCD_BENCHMARK };
    const int experiment = MIC_SPECTRUM;
    if (experiment == MIC_TEST) {
        mic_test(false);
        return;
    }

    lcd_init();
    if (experiment == LCD_BENCHMARK) {
        lcd_benchmark();
        return;
    }

    lcd_fill_rect(0, 0, WIDTH, HEIGHT, 0x0000);  // 只在启动时清屏
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_46, 0));

    if (experiment == MIC_SPECTRUM) {
        mic_spectrum();
        return;
    }

    if (experiment == MIC_BAR) {
        mic_test(true);
        return;
    }

    int old_height[BAR_COUNT] = {0};
    int frame = 0;
    TickType_t last_wake = xTaskGetTickCount();
    while (true) {
        int64_t start_us = esp_timer_get_time();
        int changed_pixels = 0;
        for (int i = 0; i < BAR_COUNT; ++i) {
            int new_h = demo_height(i, frame);
            update_bar(i, old_height[i], new_h);
            changed_pixels += BAR_WIDTH * abs(new_h - old_height[i]);
            old_height[i] = new_h;
        }

        // 每 25 帧打印一次，统计当前这一帧，计时不含日志和等待。
        if (frame % 25 == 0) {
            int64_t update_us = esp_timer_get_time() - start_us;
            ESP_LOGI("SPECTRUM", "demo  pixels=%d  update=%" PRId64 " us",
                     changed_pixels, update_us);
        }
        frame = (frame + 1) % 200;
        xTaskDelayUntil(&last_wake, pdMS_TO_TICKS(FRAME_MS));
    }
}
