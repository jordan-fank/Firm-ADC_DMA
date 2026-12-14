/**
 * @file impl_stm32_dtu_uart.c
 * @brief 实现层：把 platform_dtu_uart 适配到 USART6 + DMA 驱动。
 *
 * 本文件只做状态码映射、ops 表和中断向量转发；
 * 真正的寄存器和 DMA 操作在 VENDOR/vendor_stm32_dtu_uart.c。
 */

#include "impl_stm32_dtu_uart.h"
#include "vendor_stm32_dtu_uart.h"

/**
 * @brief STM32 DTU 串口实现对象。
 *
 * base 必须是第一个成员，便于把 impl_stm32_dtu_uart_t 当作 platform_dtu_uart_t 使用。
 */
typedef struct {
    platform_dtu_uart_t base;
} impl_stm32_dtu_uart_t;

static platform_status_t impl_stm32_dtu_uart_init(platform_dtu_uart_t *uart);
static platform_status_t impl_stm32_dtu_uart_send(platform_dtu_uart_t *uart,
                                                  const uint8_t *data,
                                                  uint32_t length);
static uint32_t impl_stm32_dtu_uart_read(platform_dtu_uart_t *uart,
                                         uint8_t *buf,
                                         uint32_t capacity);
static platform_status_t impl_stm32_dtu_uart_reset(platform_dtu_uart_t *uart);
static void impl_stm32_dtu_uart_get_stats(platform_dtu_uart_t *uart,
                                          platform_dtu_uart_stats_t *stats);

/**
 * @brief platform_dtu_uart_ops_t 操作表实例。
 */
static const platform_dtu_uart_ops_t impl_stm32_dtu_uart_ops = {
    impl_stm32_dtu_uart_init,
    impl_stm32_dtu_uart_send,
    impl_stm32_dtu_uart_read,
    impl_stm32_dtu_uart_reset,
    impl_stm32_dtu_uart_get_stats
};

static impl_stm32_dtu_uart_t impl_stm32_dtu_uart;

/**
 * @brief 只在第一次使用时绑定 base.ops 和 base.impl。
 */
static void impl_stm32_dtu_uart_bind(void)
{
    if (impl_stm32_dtu_uart.base.ops == 0) {
        impl_stm32_dtu_uart.base.ops = &impl_stm32_dtu_uart_ops;
        impl_stm32_dtu_uart.base.impl = &impl_stm32_dtu_uart;
    }
}

/**
 * @brief 把驱动层状态映射为 platform 状态。
 */
static platform_status_t impl_stm32_dtu_uart_map_status(vendor_dtu_uart_status_t status)
{
    switch (status) {
    case VENDOR_DTU_UART_OK:
        return PLATFORM_OK;
    case VENDOR_DTU_UART_BUSY:
        return PLATFORM_BUSY;
    case VENDOR_DTU_UART_INVALID_PARAM:
        return PLATFORM_INVALID_PARAM;
    default:
        return PLATFORM_ERROR;
    }
}

/**
 * @brief 初始化 USART6 + DMA。
 */
static platform_status_t impl_stm32_dtu_uart_init(platform_dtu_uart_t *uart)
{
    (void)uart;
    vendor_stm32_dtu_uart_init();
    return PLATFORM_OK;
}

/**
 * @brief 非阻塞发送。
 */
static platform_status_t impl_stm32_dtu_uart_send(platform_dtu_uart_t *uart,
                                                  const uint8_t *data,
                                                  uint32_t length)
{
    (void)uart;
    return impl_stm32_dtu_uart_map_status(
        vendor_stm32_dtu_uart_send(data, length));
}

/**
 * @brief 从接收环读取数据。
 */
static uint32_t impl_stm32_dtu_uart_read(platform_dtu_uart_t *uart,
                                         uint8_t *buf,
                                         uint32_t capacity)
{
    (void)uart;
    return vendor_stm32_dtu_uart_read(buf, capacity);
}

/**
 * @brief 清空收发状态并重新启动接收 DMA。
 */
static platform_status_t impl_stm32_dtu_uart_reset(platform_dtu_uart_t *uart)
{
    (void)uart;
    vendor_stm32_dtu_uart_reset();
    return PLATFORM_OK;
}

/**
 * @brief 读取统计信息并映射到 platform 结构体。
 */
static void impl_stm32_dtu_uart_get_stats(platform_dtu_uart_t *uart,
                                          platform_dtu_uart_stats_t *stats)
{
    vendor_stm32_dtu_uart_stats_t vendor_stats;

    (void)uart;

    if (stats == 0) {
        return;
    }

    vendor_stm32_dtu_uart_get_stats(&vendor_stats);
    stats->rx_bytes = vendor_stats.rx_bytes;
    stats->tx_bytes = vendor_stats.tx_bytes;
    stats->rx_overflow = vendor_stats.rx_overflow;
    stats->uart_error = vendor_stats.uart_error;
    stats->dma_error = vendor_stats.dma_error;
}

/**
 * @brief 获取 DTU 串口 platform 对象。
 */
platform_dtu_uart_t *impl_stm32_dtu_uart_get(void)
{
    impl_stm32_dtu_uart_bind();
    return &impl_stm32_dtu_uart.base;
}

/**
 * @brief 启动文件引用的 DMA2_Stream1_IRQHandler（USART6_RX）。
 */
void DMA2_Stream1_IRQHandler(void)
{
    vendor_stm32_dtu_uart_dma_rx_irq_handler();
}

/**
 * @brief 启动文件引用的 DMA2_Stream6_IRQHandler（USART6_TX）。
 */
void DMA2_Stream6_IRQHandler(void)
{
    vendor_stm32_dtu_uart_dma_tx_irq_handler();
}
