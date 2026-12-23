/**
 * @file vendor_stm32_bh1750.h
 * @brief 驱动层：STM32F407 I2C1（PB6/PB7）读取 BH1750 / GY-302 光照传感器。
 */

#ifndef VENDOR_STM32_BH1750_H
#define VENDOR_STM32_BH1750_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief 初始化 I2C1 并向 BH1750 发送上电与连续高分辨率测量命令。
 *
 * @return PLATFORM_OK 表示传感器应答正常；失败时返回非 PLATFORM_OK，
 *         SERVICE 层可稍后再次调用本函数重试。
 */
platform_status_t vendor_stm32_bh1750_init(void);

/**
 * @brief 读取 BH1750 最近一次 16 位原始测量值（大端）。
 *
 * @param raw 输出原始值（0~65535）。
 * @return PLATFORM_OK 表示读取成功；通信超时/无应答时返回错误。
 */
platform_status_t vendor_stm32_bh1750_read_raw(uint16_t *raw);

#endif
