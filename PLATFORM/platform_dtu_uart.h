/**
 * @file platform_dtu_uart.h
 * @brief DTU 串口抽象接口（纯头文件，不含任何 STM32 实现）。
 *
 * 为 M100MG-C1 4G DTU 提供非阻塞字节流收发：
 *   - init：初始化底层 USART6 + DMA；
 *   - send：把数据放入发送环，空间不足返回 PLATFORM_BUSY；
 *   - read：从接收环取数据，无数据返回 0；
 *   - reset：清空收发环并重新同步 DMA；
 *   - get_stats：读取收发与错误统计。
 *
 * SERVICE 层只依赖本接口，不接触 USART6/DMA 寄存器。
 */

#ifndef PLATFORM_DTU_UART_H
#define PLATFORM_DTU_UART_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief DTU 串口对象前向声明。
 */
typedef struct platform_dtu_uart platform_dtu_uart_t;

/**
 * @brief DTU 串口统计信息。
 *
 * @param rx_bytes 已读出的接收字节总数。
 * @param tx_bytes 已完成的 DMA 发送字节总数。
 * @param rx_overflow 接收环溢出丢弃的字节数。
 * @param uart_error USART 错误计数（当前保留）。
 * @param dma_error DMA 传输/直接模式/FIFO 错误计数。
 */
typedef struct {
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_overflow;
    uint32_t uart_error;
    uint32_t dma_error;
} platform_dtu_uart_stats_t;

/**
 * @brief DTU 串口操作表。
 *
 * @param init 初始化底层串口。
 * @param send 非阻塞发送 data 指向的 length 字节；发送环空间不足时返回 PLATFORM_BUSY。
 * @param read 从接收环读取最多 capacity 字节，返回实际读出的字节数。
 * @param reset 清空收发环并重新启动接收 DMA。
 * @param get_stats 读取统计信息。
 */
typedef struct {
    platform_status_t (*init)(platform_dtu_uart_t *uart);
    platform_status_t (*send)(platform_dtu_uart_t *uart,
                              const uint8_t *data,
                              uint32_t length);
    uint32_t (*read)(platform_dtu_uart_t *uart,
                     uint8_t *buf,
                     uint32_t capacity);
    platform_status_t (*reset)(platform_dtu_uart_t *uart);
    void (*get_stats)(platform_dtu_uart_t *uart,
                      platform_dtu_uart_stats_t *stats);
} platform_dtu_uart_ops_t;

/**
 * @brief DTU 串口平台对象。
 *
 * @param ops 指向实现层提供的操作表。
 * @param impl 指向实现层私有对象，platform/service 不解析其具体类型。
 */
struct platform_dtu_uart {
    const platform_dtu_uart_ops_t *ops;
    void *impl;
};

#endif
