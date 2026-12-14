/**
 * @file impl_stm32_stepper.h
 * @brief 实现层：STM32 脉冲型步进电机对象入口。
 *
 * 分层位置：SERVICE -> PLATFORM -> IMPLEMENT(本文件) -> VENDOR。
 * 本层只负责把 vendor 驱动对象暴露给板级对象集合，不直接操作寄存器。
 */

#ifndef IMPL_STM32_STEPPER_H
#define IMPL_STM32_STEPPER_H

#include "platform_stepper.h"

/**
 * @brief 获取 STM32 步进电机 platform 对象。
 *
 * @return 指向 vendor 层静态对象的指针。
 */
platform_stepper_t *impl_stm32_stepper_get(void);

#endif /* IMPL_STM32_STEPPER_H */
