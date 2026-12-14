/**
 * @file platform_time.h
 * @brief 1 ms 系统时基抽象接口（纯头文件）。
 *
 * 只提供单调递增的毫秒计数，供 DTU 命令超时、心跳和 OTA 状态机使用。
 * 不使用 SysTick：现有 delay_us/delay_xms 会重配 SysTick，二者不能共用。
 */

#ifndef PLATFORM_TIME_H
#define PLATFORM_TIME_H

#include <stdint.h>

/**
 * @brief 初始化 1 ms 时基（当前实现使用 TIM6）。
 */
void platform_time_init(void);

/**
 * @brief 获取上电以来的毫秒计数。
 *
 * @return 单调递增的毫秒数，约 49.7 天回绕。
 */
uint32_t platform_time_get_ms(void);

#endif
