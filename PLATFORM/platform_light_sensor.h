/**
 * @file platform_light_sensor.h
 * @brief 光照传感器抽象接口（BH1750 / GY-302，纯头文件）。
 *
 * 只暴露两个动作：
 *   - init：初始化传感器（I2C1 + BH1750 上电并进入连续高分辨率模式）；
 *   - read_raw：读取最近一次转换的 16 位原始值（BH1750 数据寄存器）。
 *
 * 原始值到勒克斯的换算、失败重试节奏由 SERVICE 层 light_service 负责。
 */

#ifndef PLATFORM_LIGHT_SENSOR_H
#define PLATFORM_LIGHT_SENSOR_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief 光照传感器对象前向声明。
 */
typedef struct platform_light_sensor platform_light_sensor_t;

/**
 * @brief 光照传感器操作表。
 *
 * @param init 初始化底层 I2C 与传感器。
 * @param read_raw 读取 16 位原始光照计数值。
 */
typedef struct {
    platform_status_t (*init)(platform_light_sensor_t *sensor);
    platform_status_t (*read_raw)(platform_light_sensor_t *sensor,
                                  uint16_t *raw);
} platform_light_sensor_ops_t;

/**
 * @brief 光照传感器平台对象。
 */
struct platform_light_sensor {
    const platform_light_sensor_ops_t *ops;
    void *impl;
};

#endif
