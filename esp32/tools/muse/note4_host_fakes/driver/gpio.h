#pragma once
#include "esp_err.h"
typedef int gpio_num_t;
#define GPIO_NUM_NC (-1)
#define GPIO_NUM_0 0
#define GPIO_NUM_1 1
#define GPIO_NUM_2 2
#define GPIO_NUM_3 3
#define GPIO_NUM_4 4
#define GPIO_NUM_6 6
#define GPIO_NUM_7 7
#define GPIO_NUM_8 8
#define GPIO_NUM_9 9
#define GPIO_NUM_10 10
#define GPIO_NUM_11 11
#define GPIO_NUM_12 12
#define GPIO_NUM_13 13
#define GPIO_NUM_14 14
#define GPIO_NUM_15 15
#define GPIO_NUM_16 16
#define GPIO_NUM_17 17
#define GPIO_NUM_18 18
#define GPIO_NUM_21 21
#define GPIO_NUM_38 38
#define GPIO_NUM_39 39
#define GPIO_NUM_42 42
#define GPIO_NUM_45 45
#define GPIO_NUM_46 46
#define GPIO_NUM_47 47
#define GPIO_NUM_48 48
static inline esp_err_t gpio_hold_dis(gpio_num_t g) { (void)g; return 0; }
static inline esp_err_t gpio_hold_en(gpio_num_t g) { (void)g; return 0; }
static inline esp_err_t gpio_set_level(gpio_num_t g, uint32_t l) { (void)g; (void)l; return 0; }
static inline int gpio_get_level(gpio_num_t g) { (void)g; return 1; }
