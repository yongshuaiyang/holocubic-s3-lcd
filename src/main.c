#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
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

enum { WIDTH = 240, HEIGHT = 240, ROWS = 10 };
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

    // 整个矩形颜色相同，只准备一条最多 10 行的像素数据。
    int buffer_rows = h < ROWS ? h : ROWS;
    for (int i = 0; i < w * buffer_rows; ++i) {
        pixels[2 * i] = color >> 8;
        pixels[2 * i + 1] = color & 0xFF;
    }

    // 右、下边界不计入绘制区域。最后一条可能不足 10 行。
    for (int row = 0; row < h; row += ROWS) {
        int lines = h - row < ROWS ? h - row : ROWS;
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(
            panel, x, y + row, x + w, y + row + lines, pixels));
    }
    // 等最后一块 DMA 传完才能改写 pixels。-1 表示不发送额外命令。
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, -1, NULL, 0));
}

void app_main(void)
{
    // 暂时关背光，避免初始化时看到随机图案。
    ESP_ERROR_CHECK(gpio_reset_pin(GPIO_NUM_46));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_46, 1));
    ESP_ERROR_CHECK(gpio_set_direction(GPIO_NUM_46, GPIO_MODE_OUTPUT));
    lcd_init();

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
