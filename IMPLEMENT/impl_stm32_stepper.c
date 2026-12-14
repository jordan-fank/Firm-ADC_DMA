/**
 * @file impl_stm32_stepper.c
 * @brief 实现层：把 platform_stepper 抽象转发到 STM32 vendor 驱动。
 *
 * 分层位置：SERVICE -> PLATFORM -> IMPLEMENT(本文件) -> VENDOR。
 * 当前 STM32 板只挂一路 PUL/DIR 步进电机，因此本层直接返回 vendor 对象；
 * 若以后增加第二轴，可在这里按板级配置选择不同 vendor 实例。
 */

#include "impl_stm32_stepper.h"
#include "vendor_stm32_stepper.h"

/**
 * @brief 获取 STM32 步进电机 platform 对象。
 */
platform_stepper_t *impl_stm32_stepper_get(void)
{
    return vendor_stm32_stepper_get();
}
