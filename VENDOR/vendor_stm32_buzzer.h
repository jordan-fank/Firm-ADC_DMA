/**
 * @file vendor_stm32_buzzer.h
 * @brief 驱动层：STM32F407 PB0 低电平触发有源蜂鸣器。
 */

#ifndef VENDOR_STM32_BUZZER_H
#define VENDOR_STM32_BUZZER_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief 初始化 PB0 为推挽输出，默认输出高电平（蜂鸣器静音）。
 *
 * @return PLATFORM_OK 表示初始化完成。
 */
platform_status_t vendor_stm32_buzzer_init(void);

/**
 * @brief 控制蜂鸣器鸣响或静音。
 *
 * 低电平触发模块：on 非 0 时 PB0 输出低电平，on=0 时输出高电平。
 *
 * @param on 非 0：鸣响；0：静音。
 */
void vendor_stm32_buzzer_set(uint8_t on);

#endif
