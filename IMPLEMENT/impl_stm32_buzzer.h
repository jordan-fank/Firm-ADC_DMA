/**
 * @file impl_stm32_buzzer.h
 * @brief 实现层：蜂鸣器的 platform 适配接口。
 */

#ifndef IMPL_STM32_BUZZER_H
#define IMPL_STM32_BUZZER_H

#include "platform_buzzer.h"

/**
 * @brief 获取 STM32 蜂鸣器的 platform 对象。
 *
 * @return 指向静态 platform_buzzer_t 对象的指针。
 */
platform_buzzer_t *impl_stm32_buzzer_get(void);

#endif
