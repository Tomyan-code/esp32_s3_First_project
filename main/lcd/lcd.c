#include "lcd.h"
#include "image.h"
#include "driver/ledc.h"

static const char *TAG = "project";


#define I2C_MASTER_SCL_IO 2       // 时钟线
#define I2C_MASTER_SDA_IO 1       // 数据线
#define pca9557_SENSOR_ADDR 0x19  // 扩展io接口芯片pca9557的地址
#define I2C_MASTER_FREQ_HZ 100000 // 主时钟频率100kHz

// pca9557芯片的四个寄存器地址
#define PCA9557_REG0_ADDR 0x00 /*pca9557的输入端口寄存器的地址  只读，反映引脚实际电平*/
#define PCA9557_REG1_ADDR 0x01 /*!pca9557的输出端口寄存器的地址 输出锁存器，决定引脚输出什么*/
#define PCA9557_REG2_ADDR 0x02 /*!< Register addresses of the Polarity inversion register */
#define PCA9557_REG3_ADDR 0x03 /*pca9557的配置寄存器的地址  决定某个引脚时输入还是输出，方向：1 = 输入，0 = 输出*/

i2c_master_bus_handle_t bus_handle; // I2C总线句柄
i2c_master_dev_handle_t dev_handle; // I2C设备句柄
esp_lcd_panel_handle_t panel_handle = NULL;
esp_lcd_panel_io_handle_t io_handle = NULL; // 面板IO句柄（xiaozhi 显示层也会用到）
esp_lcd_touch_handle_t touch_handle = NULL;

#define st7796_PIN_NUM_BK_LIGHT 42 // lcd背光引脚
#define st7796_PIN_NUM_SCLK 41     // SPI的SCLK引脚
#define st7796_PIN_NUM_MOSI 40     // SPI主设备输出引脚
#define st7796_PIN_NUM_MISO -1     // SPI主设备输入引脚
#define LCD_H_RES 240
#define LCD_HOST SPI2_HOST // 使用SPI2
#define st7796_PIN_NUM_LCD_RST -1

#define st7796_PIN_NUM_LCD_DC 39
#define st7796_PIN_NUM_LCD_CS -1
#define st7796_LCD_PIXEL_CLOCK_HZ (20 * 1000 * 1000)
#define st7796_LCD_CMD_BITS 8   // 命令的位数
#define st7796_LCD_PARAM_BITS 8 // 参数的位数

// 初始化I2C总线和设备
static void i2c_pca9557_init(i2c_master_bus_handle_t *bus_handle, i2c_master_dev_handle_t *dev_handle) {
    // 初始化IIC总线
    i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_MASTER_NUM,
        .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, bus_handle));

    // 配置IIC设备
    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = pca9557_SENSOR_ADDR,
        .scl_speed_hz = I2C_MASTER_FREQ_HZ,
    };
    // 初始化IIC设备，将其挂载到总线上面
    ESP_ERROR_CHECK(i2c_master_bus_add_device(*bus_handle, &dev_config, dev_handle));
}

// 设置PCA9557的拓展IO口的模式
esp_err_t pca9557_set_mode(i2c_master_dev_handle_t dev_handle, PinNum_t pin_num, Mode_t mode) {
    // 读取pca9557配置寄存器的状态
    uint8_t addr = PCA9557_REG3_ADDR;
    uint8_t status = 0;
    ESP_ERROR_CHECK(i2c_master_transmit_receive(dev_handle, &addr, 1, &status, 1, -1));

    // 设置引脚模式,但是不能影响其他引脚
    if (mode) {
        status &= ~(1 << pin_num);
    } else
        status |= (1 << pin_num);

    // 把最新状态写回配置寄存器中
    uint8_t write_buf[2] = {addr, status};
    return i2c_master_transmit(dev_handle, write_buf, sizeof(write_buf), 100);
}

// 设置PCA9557的拓展IO口的电平, 注意:引脚必须配置为输出模式
esp_err_t pca9557_set_level(i2c_master_dev_handle_t dev_handle, PinNum_t pin_num, PinLevel_t level) {
    // 读取pca9557输出端口寄存器的状态
    uint8_t addr = PCA9557_REG1_ADDR;
    uint8_t status = 0;
    ESP_ERROR_CHECK(i2c_master_transmit_receive(dev_handle, &addr, 1, &status, 1, -1));

    // 设置引脚电平,但是不能影响其他引脚
    if (!level) {
        status &= ~(1 << pin_num);
    } else
        status |= (1 << pin_num);

    // 把最新状态写回配置寄存器中
    uint8_t write_buf[2] = {addr, status};
    return i2c_master_transmit(dev_handle, write_buf, sizeof(write_buf), 100);
}

// 背光 PWM（LEDC）：使用 timer2/channel2，避开摄像头 XCLK 的 timer0/channel0
#define LCD_BK_LEDC_SPEED_MODE LEDC_LOW_SPEED_MODE
#define LCD_BK_LEDC_TIMER LEDC_TIMER_2
#define LCD_BK_LEDC_CHANNEL LEDC_CHANNEL_2
#define LCD_BK_LEDC_DUTY_RES LEDC_TIMER_10_BIT
#define LCD_BK_LEDC_FREQ_HZ 20000
#define LCD_BK_LEDC_MAX_DUTY ((1 << 10) - 1)

static bool s_backlight_inited = false;

static esp_err_t lcd_backlight_init(void) {
    ledc_timer_config_t timer_cfg = {
        .speed_mode = LCD_BK_LEDC_SPEED_MODE,
        .duty_resolution = LCD_BK_LEDC_DUTY_RES,
        .timer_num = LCD_BK_LEDC_TIMER,
        .freq_hz = LCD_BK_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t ret = ledc_timer_config(&timer_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LEDC timer config failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ledc_channel_config_t ch_cfg = {
        .gpio_num = st7796_PIN_NUM_BK_LIGHT,
        .speed_mode = LCD_BK_LEDC_SPEED_MODE,
        .channel = LCD_BK_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LCD_BK_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ret = ledc_channel_config(&ch_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LEDC channel config failed: %s", esp_err_to_name(ret));
        return ret;
    }
    s_backlight_inited = true;
    return ESP_OK;
}

static void lcd_backlight_set_duty(uint32_t duty) {
    if (!s_backlight_inited) {
        return;
    }
    ledc_set_duty(LCD_BK_LEDC_SPEED_MODE, LCD_BK_LEDC_CHANNEL, duty);
    ledc_update_duty(LCD_BK_LEDC_SPEED_MODE, LCD_BK_LEDC_CHANNEL);
}

// 打开屏幕背光（满亮度）
static void lcd_backlight_turn_on(void) {
    lcd_backlight_set_duty(LCD_BK_LEDC_MAX_DUTY);
    ESP_LOGI(TAG, "LCD backlight turn on");
}

// 关闭屏幕背光
static void lcd_backlight_turn_off(void) {
    lcd_backlight_set_duty(0);
    ESP_LOGI(TAG, "LCD backlight turn off");
}

// 设置屏幕背光亮度 0~100（供 xiaozhi 适配层调用）
void lcd_backlight_set(int percent) {
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = (uint32_t)((percent * LCD_BK_LEDC_MAX_DUTY) / 100);
    lcd_backlight_set_duty(duty);
}

/*
 * 四角实测：
 *   物理左上 -> 原始 (raw_x=27,  raw_y=448)
 *   物理右上 -> 原始 (raw_x=9,   raw_y=6)
 *   物理左下 -> 原始 (raw_x=304, raw_y=445)
 *   物理右下 -> 原始 (raw_x=278, raw_y=30)
 *
 * FT6x36 的 raw_x 对应屏幕纵向，raw_y 对应屏幕横向且方向相反。
 * 不能直接用 esp_lcd_touch 的 swap_xy + mirror_x 组合：通用层会先镜像再换轴，
 * 在 x_max/y_max 不同的情况下会把镜像作用到错误的轴上（之前出现 y>320）。
 * 这里显式完成“换轴 + 横向镜像”，并把所有标志位清零，由本回调给出最终屏幕坐标。
 */
static void touch_process_coordinates(esp_lcd_touch_handle_t tp, uint16_t *x, uint16_t *y,
                                      uint16_t *strength, uint8_t *point_num, uint8_t max_point_num)
{
    (void)strength;
    (void)max_point_num;
    if (x == NULL || y == NULL || point_num == NULL) {
        return;
    }
    uint16_t width = (tp != NULL && tp->config.x_max > 0) ? tp->config.x_max : 480;
    uint16_t height = (tp != NULL && tp->config.y_max > 0) ? tp->config.y_max : 320;
    for (uint8_t i = 0; i < *point_num; ++i) {
        uint16_t raw_x = x[i];
        uint16_t raw_y = y[i];
        if (raw_y >= width) {
            raw_y = width - 1;
        }
        if (raw_x >= height) {
            raw_x = height - 1;
        }
        x[i] = (uint16_t)(width - 1 - raw_y);
        y[i] = raw_x;
    }
}

void lcd_pca9557_i2c_touch() {
    uint8_t data[2];
    i2c_pca9557_init(&bus_handle, &dev_handle);    // IIC总线和设备的初始化
    ESP_LOGI(TAG, "I2C initialized successfully"); // 输出日志

    // 设置IO拓展器的IO0引脚的模式为输出模式  IO0 -- LCD_CS
    pca9557_set_mode(dev_handle, PCA9557_IO0, OUTPUT_MODE);

    // 高电平代表空闲
    pca9557_set_level(dev_handle, PCA9557_IO0, HIGH_LEVEL);

    // lcd屏初始化
    ESP_LOGI(TAG, "Init LCD backlight PWM");
    ESP_ERROR_CHECK(lcd_backlight_init());

    // 初始化SPI总线
    ESP_LOGI(TAG, "Initialize SPI bus");
    spi_bus_config_t buscfg = {
        .sclk_io_num = st7796_PIN_NUM_SCLK,
        .mosi_io_num = st7796_PIN_NUM_MOSI,
        .miso_io_num = st7796_PIN_NUM_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * 20 * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

    // 拉低LCD_CS引脚,表示通信开始
    pca9557_set_level(dev_handle, PCA9557_IO0, LOW_LEVEL);

    // 抽象出一套panel IO, 来对lcd进行处理
    ESP_LOGI(TAG, "Install panel IO");
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = st7796_PIN_NUM_LCD_DC,
        .cs_gpio_num = st7796_PIN_NUM_LCD_CS,
        .pclk_hz = st7796_LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = st7796_LCD_CMD_BITS,
        .lcd_param_bits = st7796_LCD_PARAM_BITS,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    // Attach the LCD to the SPI bus
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &io_handle));

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = st7796_PIN_NUM_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };

    // 初始化ST7796驱动
    ESP_LOGI(TAG, "Install ST7796 panel driver");
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7796(io_handle, &panel_config, &panel_handle));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle)); // 重置 LCD 数据面板
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));  // 执行基本的数据面板初始化

    // 开启颜色反转
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));

    // 镜像XY
    // esp_lcd_panel_mirror(x, y) 里的 x、y 指的是面板自己的原生坐标轴
    // 面板原生是 320(x) × 480(y)
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_handle, true, true));

    // 交换XY
    esp_lcd_panel_swap_xy(panel_handle, true);

    // 控制ST7796的显示开启
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));

    // 打开背光前先刷黑，避免开机到摄像头/UI 初始化之间出现随机旧画面。
    static uint16_t s_black_row[480];
    for (int y = 0; y < 320; ++y) {
        esp_lcd_panel_draw_bitmap(panel_handle, 0, y, 480, y + 1, s_black_row);
    }

    // 打开LCD的背光
    lcd_backlight_turn_on();

    // 初始化和配置触摸点击
    esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT6x36_CONFIG();
    tp_io_config.scl_speed_hz = 100000;

    // 把触摸屏挂载到IIC总线上
    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(bus_handle, &tp_io_config, &tp_io_handle));

    esp_lcd_touch_config_t tp_cfg = {
        .x_max = 480,
        .y_max = 320,
        .rst_gpio_num = -1,
        .int_gpio_num = -1,
        .levels =
            {
                .reset = 0,
                .interrupt = 0,
            },
        .flags =
            {
                .swap_xy = 0,
                .mirror_x = 0,
                .mirror_y = 0,
            },
        .process_coordinates = touch_process_coordinates,
    };
    esp_err_t touch_ret = esp_lcd_touch_new_i2c_ft6x36(tp_io_handle, &tp_cfg, &touch_handle);
    if (touch_ret != ESP_OK) {
        ESP_LOGE(TAG, "FT6x36 touch init failed: %s", esp_err_to_name(touch_ret));
        touch_handle = NULL;
    } else {
        ESP_LOGI(TAG, "FT6x36 touch initialized");
    }

    // while (1) {

    //     // 读取触摸屏坐标信息并打印
    //     esp_lcd_touch_read_data(tp);

    //     // 获取触摸屏坐标
    //     uint16_t touch_x = 0;
    //     uint16_t touch_y = 0;
    //     uint16_t touch_strength[1];
    //     uint8_t touch_cnt = 0;

    //     bool touchpad_pressed = esp_lcd_touch_get_coordinates(tp, &touch_x, &touch_y, touch_strength, &touch_cnt, 1);
    //     if (touchpad_pressed)
    //         printf("x=%d y=%d\n", touch_x, touch_y);
    // }
}

/******
 错误检查：
ESP_ERROR_CHECK = “这一步必须成功，否则把错误码、文件、行号、函数、表达式全部打到串口然后重启”。
 它是调试期的快速失败工具，不是错误处理策略——可恢复的错误、要向上传递的错误、生产环境，都应该换成显式的判断和重试。
 */

/*
esp_lcd_panel_draw_bitmap(panel_handle, 0, y, 20, y +  1, color_red);
函数说明：
首先：“数据是按行组织的，每行沿 x 轴走”，数据永远沿逻辑 x 轴排列
就是说，他写入像素点是一行一行写入的，而写入的行就是x轴，
        不管x轴是纵向还是横向，都是沿着x轴一行一行写入

图片与该函数的联系：
图片的宽度 = 每行的像素数 = 窗口的 x_end - x_start，三者在数值上必须完全相等。
而且图片的高度 = 行数 = y_end - y_start。
*/
