#ifndef _LCD_H
#define _LCD_H

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2c_slave.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st7796.h"
#include "esp_lcd_touch_ft6x36.h"
#include "esp_lcd_types.h"
#include "esp_log.h"
#include "hal/i2c_types.h"
#include "hal/lcd_types.h"
#include "sdkconfig.h"
#include <stdio.h>
#include <sys/lock.h>
#include <sys/param.h>
#include <unistd.h>

#define I2C_MASTER_NUM I2C_NUM_0 // 主设备I2C编号

// 头文件中变量只能声明，不能定义
extern i2c_master_bus_handle_t bus_handle;  // I2C总线句柄
extern i2c_master_dev_handle_t dev_handle;  // I2C设备句柄
extern esp_lcd_panel_handle_t panel_handle; // 面板句柄
extern esp_lcd_panel_io_handle_t io_handle; // 面板IO句柄
extern esp_lcd_touch_handle_t touch_handle; // FT6x36 触摸句柄

// 扩展芯片的IO接口
typedef enum {
    PCA9557_IO0 = 0,
    PCA9557_IO1,
    PCA9557_IO2,
    PCA9557_IO3,
    PCA9557_IO4,
    PCA9557_IO5,
    PCA9557_IO6,
    PCA9557_IO7
} PinNum_t;

// 输入输出模式
typedef enum { INPUT_MODE = 0, OUTPUT_MODE } Mode_t;

// 高低电平
typedef enum { LOW_LEVEL = 0, HIGH_LEVEL } PinLevel_t;

void lcd_pca9557_i2c_touch();
// 设置屏幕背光亮度 0~100
void lcd_backlight_set(int percent);
// 设置io扩展芯片上某引脚的电平为高电平/低电平
esp_err_t pca9557_set_level(i2c_master_dev_handle_t dev_handle, PinNum_t pin_num, PinLevel_t level);
// 设置io扩展芯片上某引脚的模式为输入/输出
esp_err_t pca9557_set_mode(i2c_master_dev_handle_t dev_handle, PinNum_t pin_num, Mode_t mode);

#endif
