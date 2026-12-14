/**
 * @file vendor_stm32_dtu_uart.h
 * @brief 驱动层：USART6 + DMA 的 M100MG-C1 DTU 串口驱动。
 *
 * 资源分配：
 *   - USART6：PC6=TX、PC7=RX，AF8，115200 8N1；
 *   - RX DMA：DMA2_Stream1 / Channel5，循环模式，4 KB；
 *   - TX DMA：DMA2_Stream6 / Channel5，普通模式，4 KB 软件发送环。
 *
 * 本层只做寄存器与 DMA 操作，不解析 DTU 协议。
 */

#ifndef VENDOR_STM32_DTU_UART_H
#define VENDOR_STM32_DTU_UART_H

#include <stdint.h>

#define VENDOR_DTU_UART_BAUDRATE         115200U
#define VENDOR_DTU_UART_RX_BUFFER_SIZE   4096U
#define VENDOR_DTU_UART_TX_BUFFER_SIZE   4096U

/**
 * @brief 驱动层返回状态。
 */
typedef enum {
    VENDOR_DTU_UART_OK = 0,
    VENDOR_DTU_UART_BUSY = -1,
    VENDOR_DTU_UART_ERROR = -2,
    VENDOR_DTU_UART_INVALID_PARAM = -3
} vendor_dtu_uart_status_t;

/**
 * @brief 驱动层统计信息。
 */
typedef struct {
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_overflow;
    uint32_t uart_error;
    uint32_t dma_error;
} vendor_stm32_dtu_uart_stats_t;

/**
 * @brief 初始化 USART6、GPIO 和 DMA。
 */
void vendor_stm32_dtu_uart_init(void);

/**
 * @brief 非阻塞发送；发送环空间不足时返回 VENDOR_DTU_UART_BUSY。
 */
vendor_dtu_uart_status_t vendor_stm32_dtu_uart_send(const uint8_t *data,
                                                    uint32_t length);

/**
 * @brief 从接收环读取数据，返回实际读出的字节数。
 */
uint32_t vendor_stm32_dtu_uart_read(uint8_t *buf, uint32_t capacity);

/**
 * @brief 清空收发环并重新启动接收 DMA。
 */
void vendor_stm32_dtu_uart_reset(void);

/**
 * @brief 读取统计信息。
 */
void vendor_stm32_dtu_uart_get_stats(vendor_stm32_dtu_uart_stats_t *stats);

/**
 * @brief DMA2_Stream1（USART6_RX）中断入口。
 */
void vendor_stm32_dtu_uart_dma_rx_irq_handler(void);

/**
 * @brief DMA2_Stream6（USART6_TX）中断入口。
 */
void vendor_stm32_dtu_uart_dma_tx_irq_handler(void);

#endif
