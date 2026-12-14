/**
 * @file vendor_stm32_stepper.h
 * @brief STM32 脉冲型步进电机驱动（PUL/DIR）对外入口。
 *
 * 当前硬件映射：
 *   - PUL：PD12 / TIM4_CH1（AF2，硬件 PWM 输出脉冲）；
 *   - DIR：PD11（普通 GPIO 输出方向）；
 *   - ENA：不接（TL60-P 手册允许使能端悬空）。
 *
 * 该接口只返回 platform_stepper_t 对象，上层通过 ops 调用，不接触寄存器。
 */

#ifndef VENDOR_STM32_STEPPER_H
#define VENDOR_STM32_STEPPER_H

#include "platform_stepper.h"

/**
 * @brief 获取 STM32 脉冲型步进电机 platform 对象。
 *
 * @return 指向静态 platform_stepper_t 对象的指针。
 */
platform_stepper_t *vendor_stm32_stepper_get(void);

#endif /* VENDOR_STM32_STEPPER_H */
