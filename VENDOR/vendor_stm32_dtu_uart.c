/**
 * @file vendor_stm32_dtu_uart.c
 * @brief 驱动层：USART6 + DMA 的 M100MG-C1 DTU 串口实现。
 *
 * 收发模型：
 *   - RX：DMA2_Stream1/Channel5 循环写入 4 KB 缓冲区；主循环按 NDTR 计算写指针，
 *         配合 DMA TC 计数处理回绕和溢出。
 *   - TX：4 KB 软件环；send() 只拷贝并启动 DMA，不阻塞；DMA 完成后由
 *         DMA2_Stream6 中断推进 tail 并启动下一段。
 *
 * 中断优先级：ADC 为抢占 0；USART6 DMA 与 USB 同为抢占 1、子优先级 0，
 * 低于 ADC，不会打断采样传输。本文件不解析任何 DTU 命令，也不操作 USART1。
 */

#include "vendor_stm32_dtu_uart.h"
#include "stm32f4xx.h"
#include "stm32f4xx_dma.h"
#include "stm32f4xx_gpio.h"
#include "stm32f4xx_rcc.h"
#include "stm32f4xx_usart.h"
#include "misc.h"
#include <string.h>

#define VENDOR_DTU_UART_RX_DMA_STREAM   DMA2_Stream1
#define VENDOR_DTU_UART_TX_DMA_STREAM   DMA2_Stream6
#define VENDOR_DTU_UART_DMA_CHANNEL     DMA_Channel_5

static uint8_t vendor_dtu_rx_buffer[VENDOR_DTU_UART_RX_BUFFER_SIZE];
static uint8_t vendor_dtu_tx_buffer[VENDOR_DTU_UART_TX_BUFFER_SIZE];

static volatile uint32_t vendor_dtu_rx_read_total;
static volatile uint32_t vendor_dtu_rx_wrap;
static volatile uint32_t vendor_dtu_rx_bytes;
static volatile uint32_t vendor_dtu_rx_overflow;

static volatile uint32_t vendor_dtu_tx_head;
static volatile uint32_t vendor_dtu_tx_tail;
static volatile uint32_t vendor_dtu_tx_dma_len;
static volatile uint8_t vendor_dtu_tx_busy;
static volatile uint32_t vendor_dtu_tx_bytes;

static volatile uint32_t vendor_dtu_uart_error;
static volatile uint32_t vendor_dtu_dma_error;

static void vendor_dtu_uart_gpio_init(void);
static void vendor_dtu_uart_usart_init(void);
static void vendor_dtu_uart_rx_dma_init(void);
static void vendor_dtu_uart_tx_dma_init(void);
static void vendor_dtu_uart_nvic_init(void);
static uint32_t vendor_dtu_tx_used(void);
static void vendor_dtu_tx_kick(void);

/**
 * @brief 计算 TX 软件环中尚未发送的字节数。
 */
static uint32_t vendor_dtu_tx_used(void)
{
    uint32_t head = vendor_dtu_tx_head;
    uint32_t tail = vendor_dtu_tx_tail;

    if (head >= tail) {
        return head - tail;
    }

    return VENDOR_DTU_UART_TX_BUFFER_SIZE - (tail - head);
}

/**
 * @brief 启动下一段 TX DMA。
 *
 * 调用者可以是主循环或 DMA TX 中断；tx_busy 保证同一时刻只有一个 DMA 段。
 */
static void vendor_dtu_tx_kick(void)
{
    uint32_t used;
    uint32_t first;

    if (vendor_dtu_tx_busy != 0U) {
        return;
    }

    used = vendor_dtu_tx_used();
    if (used == 0U) {
        return;
    }

    first = VENDOR_DTU_UART_TX_BUFFER_SIZE - vendor_dtu_tx_tail;
    if (first > used) {
        first = used;
    }

    DMA_Cmd(VENDOR_DTU_UART_TX_DMA_STREAM, DISABLE);
    while (DMA_GetCmdStatus(VENDOR_DTU_UART_TX_DMA_STREAM) != DISABLE) {
    }

    DMA_ClearFlag(VENDOR_DTU_UART_TX_DMA_STREAM,
                  DMA_FLAG_TCIF6 | DMA_FLAG_TEIF6 |
                  DMA_FLAG_DMEIF6 | DMA_FLAG_FEIF6);

    DMA_MemoryTargetConfig(VENDOR_DTU_UART_TX_DMA_STREAM,
                           (uint32_t)&vendor_dtu_tx_buffer[vendor_dtu_tx_tail],
                           DMA_Memory_0);
    DMA_SetCurrDataCounter(VENDOR_DTU_UART_TX_DMA_STREAM, (uint16_t)first);

    vendor_dtu_tx_dma_len = first;
    vendor_dtu_tx_busy = 1U;
    DMA_Cmd(VENDOR_DTU_UART_TX_DMA_STREAM, ENABLE);
}

/**
 * @brief 配置 PC6/PC7 为 USART6 复用功能。
 */
static void vendor_dtu_uart_gpio_init(void)
{
    GPIO_InitTypeDef gpio;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOC, ENABLE);

    gpio.GPIO_Pin = GPIO_Pin_6 | GPIO_Pin_7;
    gpio.GPIO_Mode = GPIO_Mode_AF;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd = GPIO_PuPd_UP;
    GPIO_Init(GPIOC, &gpio);

    GPIO_PinAFConfig(GPIOC, GPIO_PinSource6, GPIO_AF_USART6);
    GPIO_PinAFConfig(GPIOC, GPIO_PinSource7, GPIO_AF_USART6);
}

/**
 * @brief 配置 USART6 为 115200 8N1，并打开 DMA 请求。
 */
static void vendor_dtu_uart_usart_init(void)
{
    USART_InitTypeDef usart;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_USART6, ENABLE);

    USART_StructInit(&usart);
    usart.USART_BaudRate = VENDOR_DTU_UART_BAUDRATE;
    usart.USART_WordLength = USART_WordLength_8b;
    usart.USART_StopBits = USART_StopBits_1;
    usart.USART_Parity = USART_Parity_No;
    usart.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    usart.USART_Mode = USART_Mode_Rx | USART_Mode_Tx;
    USART_Init(USART6, &usart);
    USART_Cmd(USART6, ENABLE);

    USART_DMACmd(USART6, USART_DMAReq_Rx | USART_DMAReq_Tx, ENABLE);
}

/**
 * @brief 配置 USART6_RX DMA：循环模式写入 4 KB 缓冲。
 */
static void vendor_dtu_uart_rx_dma_init(void)
{
    DMA_InitTypeDef dma;

    DMA_Cmd(VENDOR_DTU_UART_RX_DMA_STREAM, DISABLE);
    while (DMA_GetCmdStatus(VENDOR_DTU_UART_RX_DMA_STREAM) != DISABLE) {
    }
    DMA_DeInit(VENDOR_DTU_UART_RX_DMA_STREAM);
    DMA_ClearFlag(VENDOR_DTU_UART_RX_DMA_STREAM,
                  DMA_FLAG_TCIF1 | DMA_FLAG_TEIF1 |
                  DMA_FLAG_DMEIF1 | DMA_FLAG_FEIF1);

    DMA_StructInit(&dma);
    dma.DMA_Channel = VENDOR_DTU_UART_DMA_CHANNEL;
    dma.DMA_PeripheralBaseAddr = (uint32_t)&(USART6->DR);
    dma.DMA_Memory0BaseAddr = (uint32_t)vendor_dtu_rx_buffer;
    dma.DMA_DIR = DMA_DIR_PeripheralToMemory;
    dma.DMA_BufferSize = VENDOR_DTU_UART_RX_BUFFER_SIZE;
    dma.DMA_PeripheralInc = DMA_PeripheralInc_Disable;
    dma.DMA_MemoryInc = DMA_MemoryInc_Enable;
    dma.DMA_PeripheralDataSize = DMA_PeripheralDataSize_Byte;
    dma.DMA_MemoryDataSize = DMA_MemoryDataSize_Byte;
    dma.DMA_Mode = DMA_Mode_Circular;
    dma.DMA_Priority = DMA_Priority_Medium;
    dma.DMA_FIFOMode = DMA_FIFOMode_Disable;
    dma.DMA_FIFOThreshold = DMA_FIFOThreshold_HalfFull;
    dma.DMA_MemoryBurst = DMA_MemoryBurst_Single;
    dma.DMA_PeripheralBurst = DMA_PeripheralBurst_Single;
    DMA_Init(VENDOR_DTU_UART_RX_DMA_STREAM, &dma);
    DMA_ITConfig(VENDOR_DTU_UART_RX_DMA_STREAM,
                 DMA_IT_TC | DMA_IT_TE | DMA_IT_DME, ENABLE);
    DMA_Cmd(VENDOR_DTU_UART_RX_DMA_STREAM, ENABLE);
}

/**
 * @brief 配置 USART6_TX DMA：普通模式，发送地址和长度在 kick 时更新。
 */
static void vendor_dtu_uart_tx_dma_init(void)
{
    DMA_InitTypeDef dma;

    DMA_Cmd(VENDOR_DTU_UART_TX_DMA_STREAM, DISABLE);
    while (DMA_GetCmdStatus(VENDOR_DTU_UART_TX_DMA_STREAM) != DISABLE) {
    }
    DMA_DeInit(VENDOR_DTU_UART_TX_DMA_STREAM);
    DMA_ClearFlag(VENDOR_DTU_UART_TX_DMA_STREAM,
                  DMA_FLAG_TCIF6 | DMA_FLAG_TEIF6 |
                  DMA_FLAG_DMEIF6 | DMA_FLAG_FEIF6);

    DMA_StructInit(&dma);
    dma.DMA_Channel = VENDOR_DTU_UART_DMA_CHANNEL;
    dma.DMA_PeripheralBaseAddr = (uint32_t)&(USART6->DR);
    dma.DMA_Memory0BaseAddr = (uint32_t)vendor_dtu_tx_buffer;
    dma.DMA_DIR = DMA_DIR_MemoryToPeripheral;
    dma.DMA_BufferSize = 1U;
    dma.DMA_PeripheralInc = DMA_PeripheralInc_Disable;
    dma.DMA_MemoryInc = DMA_MemoryInc_Enable;
    dma.DMA_PeripheralDataSize = DMA_PeripheralDataSize_Byte;
    dma.DMA_MemoryDataSize = DMA_MemoryDataSize_Byte;
    dma.DMA_Mode = DMA_Mode_Normal;
    dma.DMA_Priority = DMA_Priority_Medium;
    dma.DMA_FIFOMode = DMA_FIFOMode_Disable;
    dma.DMA_FIFOThreshold = DMA_FIFOThreshold_HalfFull;
    dma.DMA_MemoryBurst = DMA_MemoryBurst_Single;
    dma.DMA_PeripheralBurst = DMA_PeripheralBurst_Single;
    DMA_Init(VENDOR_DTU_UART_TX_DMA_STREAM, &dma);
    DMA_ITConfig(VENDOR_DTU_UART_TX_DMA_STREAM,
                 DMA_IT_TC | DMA_IT_TE | DMA_IT_DME, ENABLE);
    /* TX DMA 在第一次 send() 时才启动，避免初始化阶段误发。 */
}

/**
 * @brief 配置两个 DMA 流的中断优先级。
 *
 * 沿用工程现有的 NVIC_PriorityGroup_1；抢占优先级 3 低于 ADC/USB。
 */
static void vendor_dtu_uart_nvic_init(void)
{
    NVIC_InitTypeDef nvic;

    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_1);

    nvic.NVIC_IRQChannel = DMA2_Stream1_IRQn;
    nvic.NVIC_IRQChannelPreemptionPriority = 1;
    nvic.NVIC_IRQChannelSubPriority = 0;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);

    nvic.NVIC_IRQChannel = DMA2_Stream6_IRQn;
    nvic.NVIC_IRQChannelPreemptionPriority = 1;
    nvic.NVIC_IRQChannelSubPriority = 0;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);
}

/**
 * @brief 初始化 USART6 + DMA 收发。
 */
void vendor_stm32_dtu_uart_init(void)
{
    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_DMA2, ENABLE);

    vendor_dtu_rx_read_total = 0U;
    vendor_dtu_rx_wrap = 0U;
    vendor_dtu_rx_bytes = 0U;
    vendor_dtu_rx_overflow = 0U;
    vendor_dtu_tx_head = 0U;
    vendor_dtu_tx_tail = 0U;
    vendor_dtu_tx_dma_len = 0U;
    vendor_dtu_tx_busy = 0U;
    vendor_dtu_tx_bytes = 0U;
    vendor_dtu_uart_error = 0U;
    vendor_dtu_dma_error = 0U;

    vendor_dtu_uart_gpio_init();
    vendor_dtu_uart_usart_init();
    vendor_dtu_uart_rx_dma_init();
    vendor_dtu_uart_tx_dma_init();
    vendor_dtu_uart_nvic_init();
}

/**
 * @brief 非阻塞发送。
 *
 * @param data 待发送数据。
 * @param length 字节数。
 * @return OK 表示已放入软件环；BUSY 表示环空间不足。
 */
vendor_dtu_uart_status_t vendor_stm32_dtu_uart_send(const uint8_t *data,
                                                    uint32_t length)
{
    uint32_t used;
    uint32_t free_count;
    uint32_t head;
    uint32_t first;

    if ((data == 0) && (length > 0U)) {
        return VENDOR_DTU_UART_INVALID_PARAM;
    }

    if (length == 0U) {
        return VENDOR_DTU_UART_OK;
    }

    used = vendor_dtu_tx_used();
    free_count = (VENDOR_DTU_UART_TX_BUFFER_SIZE - 1U) - used;
    if (length > free_count) {
        return VENDOR_DTU_UART_BUSY;
    }

    head = vendor_dtu_tx_head;
    first = VENDOR_DTU_UART_TX_BUFFER_SIZE - head;
    if (first > length) {
        first = length;
    }

    memcpy(&vendor_dtu_tx_buffer[head], data, first);
    if (length > first) {
        memcpy(&vendor_dtu_tx_buffer[0], &data[first], length - first);
    }

    head += length;
    if (head >= VENDOR_DTU_UART_TX_BUFFER_SIZE) {
        head -= VENDOR_DTU_UART_TX_BUFFER_SIZE;
    }
    vendor_dtu_tx_head = head;

    vendor_dtu_tx_kick();
    return VENDOR_DTU_UART_OK;
}

/**
 * @brief 从接收环读出最多 capacity 字节。
 *
 * 使用 DMA TC 计数处理 4 KB 回绕；若主循环读得太慢导致覆盖，
 * 丢弃最旧的数据并累加 rx_overflow。
 */
uint32_t vendor_stm32_dtu_uart_read(uint8_t *buf, uint32_t capacity)
{
    uint32_t wrap;
    uint32_t ndtr;
    uint32_t write_pos;
    uint32_t written_total;
    uint32_t available;
    uint32_t read_pos;
    uint32_t first;

    if ((buf == 0) || (capacity == 0U)) {
        return 0U;
    }

    /*
     * 同时读取 wrap 和 NDTR；如果读取期间正好发生 DMA 回绕，重读一次，
     * 避免把“旧 wrap + 新 NDTR”拼成一个错误的写指针。
     */
    do {
        wrap = vendor_dtu_rx_wrap;
        ndtr = DMA_GetCurrDataCounter(VENDOR_DTU_UART_RX_DMA_STREAM);
    } while (wrap != vendor_dtu_rx_wrap);

    write_pos = VENDOR_DTU_UART_RX_BUFFER_SIZE - ndtr;
    if (write_pos >= VENDOR_DTU_UART_RX_BUFFER_SIZE) {
        write_pos = 0U;
    }

    written_total = (wrap * VENDOR_DTU_UART_RX_BUFFER_SIZE) + write_pos;
    available = written_total - vendor_dtu_rx_read_total;

    if (available > VENDOR_DTU_UART_RX_BUFFER_SIZE) {
        uint32_t dropped = available - VENDOR_DTU_UART_RX_BUFFER_SIZE;
        vendor_dtu_rx_read_total += dropped;
        vendor_dtu_rx_overflow += dropped;
        available = VENDOR_DTU_UART_RX_BUFFER_SIZE;
    }

    if (available == 0U) {
        return 0U;
    }

    if (available > capacity) {
        available = capacity;
    }

    read_pos = vendor_dtu_rx_read_total % VENDOR_DTU_UART_RX_BUFFER_SIZE;
    first = VENDOR_DTU_UART_RX_BUFFER_SIZE - read_pos;
    if (first > available) {
        first = available;
    }

    memcpy(buf, &vendor_dtu_rx_buffer[read_pos], first);
    if (available > first) {
        memcpy(&buf[first], &vendor_dtu_rx_buffer[0], available - first);
    }

    vendor_dtu_rx_read_total += available;
    vendor_dtu_rx_bytes += available;
    return available;
}

/**
 * @brief 清空收发状态并重新启动接收 DMA。
 */
void vendor_stm32_dtu_uart_reset(void)
{
    DMA_Cmd(VENDOR_DTU_UART_RX_DMA_STREAM, DISABLE);
    DMA_Cmd(VENDOR_DTU_UART_TX_DMA_STREAM, DISABLE);
    while (DMA_GetCmdStatus(VENDOR_DTU_UART_RX_DMA_STREAM) != DISABLE) {
    }
    while (DMA_GetCmdStatus(VENDOR_DTU_UART_TX_DMA_STREAM) != DISABLE) {
    }

    DMA_ClearFlag(VENDOR_DTU_UART_RX_DMA_STREAM,
                  DMA_FLAG_TCIF1 | DMA_FLAG_TEIF1 |
                  DMA_FLAG_DMEIF1 | DMA_FLAG_FEIF1);
    DMA_ClearFlag(VENDOR_DTU_UART_TX_DMA_STREAM,
                  DMA_FLAG_TCIF6 | DMA_FLAG_TEIF6 |
                  DMA_FLAG_DMEIF6 | DMA_FLAG_FEIF6);

    vendor_dtu_rx_read_total = 0U;
    vendor_dtu_rx_wrap = 0U;
    vendor_dtu_rx_overflow = 0U;
    vendor_dtu_tx_head = 0U;
    vendor_dtu_tx_tail = 0U;
    vendor_dtu_tx_dma_len = 0U;
    vendor_dtu_tx_busy = 0U;

    DMA_SetCurrDataCounter(VENDOR_DTU_UART_RX_DMA_STREAM,
                           (uint16_t)VENDOR_DTU_UART_RX_BUFFER_SIZE);
    DMA_Cmd(VENDOR_DTU_UART_RX_DMA_STREAM, ENABLE);
    USART_DMACmd(USART6, USART_DMAReq_Rx | USART_DMAReq_Tx, ENABLE);
}

/**
 * @brief 读取驱动统计信息。
 */
void vendor_stm32_dtu_uart_get_stats(vendor_stm32_dtu_uart_stats_t *stats)
{
    if (stats == 0) {
        return;
    }

    stats->rx_bytes = vendor_dtu_rx_bytes;
    stats->tx_bytes = vendor_dtu_tx_bytes;
    stats->rx_overflow = vendor_dtu_rx_overflow;
    stats->uart_error = vendor_dtu_uart_error;
    stats->dma_error = vendor_dtu_dma_error;
}

/**
 * @brief DMA2_Stream1 中断：处理 RX 回绕和 DMA 错误。
 */
void vendor_stm32_dtu_uart_dma_rx_irq_handler(void)
{
    if (DMA_GetITStatus(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_TCIF1) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_TCIF1);
        vendor_dtu_rx_wrap++;
    }

    if (DMA_GetITStatus(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_TEIF1) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_TEIF1);
        vendor_dtu_dma_error++;
    }

    if (DMA_GetITStatus(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_DMEIF1) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_DMEIF1);
        vendor_dtu_dma_error++;
    }

    if (DMA_GetITStatus(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_FEIF1) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_RX_DMA_STREAM, DMA_IT_FEIF1);
        vendor_dtu_dma_error++;
    }
}

/**
 * @brief DMA2_Stream6 中断：推进 TX 环并启动下一段。
 */
void vendor_stm32_dtu_uart_dma_tx_irq_handler(void)
{
    uint8_t failed = 0U;

    if (DMA_GetITStatus(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_TEIF6) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_TEIF6);
        failed = 1U;
    }

    if (DMA_GetITStatus(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_DMEIF6) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_DMEIF6);
        failed = 1U;
    }

    if (DMA_GetITStatus(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_FEIF6) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_FEIF6);
        failed = 1U;
    }

    if (failed != 0U) {
        DMA_Cmd(VENDOR_DTU_UART_TX_DMA_STREAM, DISABLE);
        while (DMA_GetCmdStatus(VENDOR_DTU_UART_TX_DMA_STREAM) != DISABLE) {
        }
        vendor_dtu_dma_error++;
        vendor_dtu_tx_tail =
            (vendor_dtu_tx_tail + vendor_dtu_tx_dma_len) %
            VENDOR_DTU_UART_TX_BUFFER_SIZE;
        vendor_dtu_tx_busy = 0U;
        vendor_dtu_tx_kick();
        return;
    }

    if (DMA_GetITStatus(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_TCIF6) != RESET) {
        DMA_ClearITPendingBit(VENDOR_DTU_UART_TX_DMA_STREAM, DMA_IT_TCIF6);
        DMA_Cmd(VENDOR_DTU_UART_TX_DMA_STREAM, DISABLE);
        while (DMA_GetCmdStatus(VENDOR_DTU_UART_TX_DMA_STREAM) != DISABLE) {
        }

        vendor_dtu_tx_tail =
            (vendor_dtu_tx_tail + vendor_dtu_tx_dma_len) %
            VENDOR_DTU_UART_TX_BUFFER_SIZE;
        vendor_dtu_tx_bytes += vendor_dtu_tx_dma_len;
        vendor_dtu_tx_busy = 0U;
        vendor_dtu_tx_kick();
    }
}
