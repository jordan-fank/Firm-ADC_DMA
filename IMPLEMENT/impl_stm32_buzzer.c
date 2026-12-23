/**
 * @file impl_stm32_buzzer.c
 * @brief 实现层：把 platform_buzzer 适配到 VENDOR PB0 蜂鸣器驱动。
 */

#include "impl_stm32_buzzer.h"
#include "vendor_stm32_buzzer.h"

/**
 * @brief STM32 蜂鸣器实现对象（base 必须是第一个成员）。
 */
typedef struct {
    platform_buzzer_t base;
} impl_stm32_buzzer_t;

static platform_status_t impl_stm32_buzzer_init(platform_buzzer_t *buzzer);
static void impl_stm32_buzzer_set(platform_buzzer_t *buzzer, uint8_t on);

/**
 * @brief platform_buzzer_ops_t 操作表。
 */
static const platform_buzzer_ops_t impl_stm32_buzzer_ops = {
    impl_stm32_buzzer_init,
    impl_stm32_buzzer_set
};

static impl_stm32_buzzer_t impl_stm32_buzzer;

/**
 * @brief 只在第一次使用时绑定 base.ops 和 base.impl。
 */
static void impl_stm32_buzzer_bind(void)
{
    if (impl_stm32_buzzer.base.ops == 0) {
        impl_stm32_buzzer.base.ops = &impl_stm32_buzzer_ops;
        impl_stm32_buzzer.base.impl = &impl_stm32_buzzer;
    }
}

/**
 * @brief 初始化蜂鸣器控制引脚。
 */
static platform_status_t impl_stm32_buzzer_init(platform_buzzer_t *buzzer)
{
    (void)buzzer;
    return vendor_stm32_buzzer_init();
}

/**
 * @brief 控制蜂鸣器鸣响/静音。
 */
static void impl_stm32_buzzer_set(platform_buzzer_t *buzzer, uint8_t on)
{
    (void)buzzer;
    vendor_stm32_buzzer_set(on);
}

/**
 * @brief 获取 STM32 蜂鸣器 platform 对象。
 */
platform_buzzer_t *impl_stm32_buzzer_get(void)
{
    impl_stm32_buzzer_bind();
    return &impl_stm32_buzzer.base;
}
