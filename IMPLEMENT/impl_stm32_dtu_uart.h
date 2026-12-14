/**
 * @file impl_stm32_dtu_uart.h
 * @brief 实现层：把 platform_dtu_uart 适配到 STM32 USART6 + DMA。
 */

#ifndef IMPL_STM32_DTU_UART_H
#define IMPL_STM32_DTU_UART_H

#include "platform_dtu_uart.h"

/**
 * @brief 获取绑定到 USART6 的 DTU 串口 platform 对象。
 *
 * @return 指向静态 base 对象的指针。
 */
platform_dtu_uart_t *impl_stm32_dtu_uart_get(void);

#endif
