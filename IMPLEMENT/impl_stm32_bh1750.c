/**
 * @file impl_stm32_bh1750.c
 * @brief 实现层：把 platform_light_sensor 适配到 VENDOR BH1750 驱动。
 */

#include "impl_stm32_bh1750.h"
#include "vendor_stm32_bh1750.h"

/**
 * @brief STM32 光照传感器实现对象（base 必须是第一个成员）。
 */
typedef struct {
    platform_light_sensor_t base;
} impl_stm32_bh1750_t;

static platform_status_t impl_stm32_bh1750_init(platform_light_sensor_t *sensor);
static platform_status_t impl_stm32_bh1750_read_raw(platform_light_sensor_t *sensor,
                                                    uint16_t *raw);

/**
 * @brief platform_light_sensor_ops_t 操作表。
 */
static const platform_light_sensor_ops_t impl_stm32_bh1750_ops = {
    impl_stm32_bh1750_init,
    impl_stm32_bh1750_read_raw
};

static impl_stm32_bh1750_t impl_stm32_bh1750;

/**
 * @brief 只在第一次使用时绑定 base.ops 和 base.impl。
 */
static void impl_stm32_bh1750_bind(void)
{
    if (impl_stm32_bh1750.base.ops == 0) {
        impl_stm32_bh1750.base.ops = &impl_stm32_bh1750_ops;
        impl_stm32_bh1750.base.impl = &impl_stm32_bh1750;
    }
}

/**
 * @brief 初始化 BH1750（I2C1 + 连续高分辨率模式）。
 */
static platform_status_t impl_stm32_bh1750_init(platform_light_sensor_t *sensor)
{
    (void)sensor;
    return vendor_stm32_bh1750_init();
}

/**
 * @brief 读取 BH1750 原始测量值。
 */
static platform_status_t impl_stm32_bh1750_read_raw(platform_light_sensor_t *sensor,
                                                    uint16_t *raw)
{
    (void)sensor;
    return vendor_stm32_bh1750_read_raw(raw);
}

/**
 * @brief 获取 STM32 BH1750 platform 对象。
 */
platform_light_sensor_t *impl_stm32_bh1750_get(void)
{
    impl_stm32_bh1750_bind();
    return &impl_stm32_bh1750.base;
}
