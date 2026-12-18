#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
为什么必须用 1ULL
因为掩码是 uint64_t，而 S3 的引脚号最大到 48。
若写 1 << 10，类型是 int（32 位），到 32 位以上会发生未定义行为；(1u << 32) 也是未定义行为。所以统一写 1ULL 最稳妥。
*/

// 宏定义了，但是未使用，直接写配置更直观
#define GPIO_IO_10 (1ULL << 10) // 只配 GPIO10 → 二进制 0b100_0000_0000 = 1024
#define GPIO_IO_11 (1ULL << 11) // 只配 GPIO11
#define ESP_INTR_FLAG_DEFAULT 0 // 中断服务参数，默认为0

volatile static int cnt = 0;
// 中断处理函数
static void IRAM_ATTR gpio_isr_handler(void *arg) { cnt++; }

void led_light() {

    // 初始化配置
    gpio_config_t io_conf = {};            // 配置结构体初始化为0
    io_conf.intr_type = GPIO_INTR_DISABLE; // 禁用中断
    io_conf.mode = GPIO_MODE_OUTPUT;       // 设置为输出模式
    io_conf.pin_bit_mask = (1ULL << 10);   // 配置引脚10
    io_conf.pull_down_en = 0;              // 禁用下拉
    io_conf.pull_up_en = 0;                // 禁用上拉
    gpio_config(&io_conf);                 // 设置
    gpio_set_level(10, cnt);               // 点亮led灯，引脚I0 10

    // 启用中断，下降沿触发
    io_conf.intr_type = GPIO_INTR_NEGEDGE;
    io_conf.pin_bit_mask = (1ULL << 11); // 配置引脚11
    io_conf.mode = GPIO_MODE_INPUT;      // 设置模式为输入模式
    io_conf.pull_up_en = 1;              // 看原理图，启用上拉
    gpio_config(&io_conf);               // 将上面配置写进结构体

    gpio_install_isr_service(ESP_INTR_FLAG_DEFAULT);  // 安装中断服务
    gpio_isr_handler_add(11, gpio_isr_handler, NULL); // 添加sw3开关的中断处理函数

    gpio_set_level(10, 0);
    while (1) {
        printf("cnt: %d\n", cnt);
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        gpio_set_level(10, cnt % 2);
    }
}