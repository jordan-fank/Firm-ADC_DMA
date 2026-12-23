/**
 * @file impl_stm32_bh1750.h
 * @brief 实现层：BH1750 光照传感器的 platform 适配接口。
 */

#ifndef IMPL_STM32_BH1750_H
#define IMPL_STM32_BH1750_H

#include "platform_light_sensor.h"

/**
 * @brief 获取 STM32 BH1750 光照传感器的 platform 对象。
 *
 * @return 指向静态 platform_light_sensor_t 对象的指针。
 */
platform_light_sensor_t *impl_stm32_bh1750_get(void);

#endif
