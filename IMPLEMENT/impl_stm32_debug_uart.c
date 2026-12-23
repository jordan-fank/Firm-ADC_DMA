/**
 * @file impl_stm32_debug_uart.c
 * @brief 实现层：把 platform_debug_uart 适配到 USART1（PA9/PA10）。
 *
 * 调试串口只有“初始化”一个动作，且只输出不参与业务数据通路，
 * 因此直接调用 ST 标准外设库完成 GPIO 复用与 USART 配置，未再单独拆 vendor 文件。
 *
 * 发送（非阻塞）：printf 的 fputc 与 platform write_bytes 都只把字节写入
 *   4 KB 发送环，由 DMA2_Stream7 后台搬给 USART1。
 *   - write_bytes 要求整段入环，环空间不足时返回 PLATFORM_BUSY（不写半帧），
 *     link_service 会在下一次 poll 重试；保证 AA55 帧原子。
 *   - fputc 环满时丢弃该字符，绝不阻塞主循环（避免拖慢 ADC/USB 搬运）。
 *   - 接收仍是 DMA2_Stream2 循环缓冲 + 读游标，非阻塞。
 *
 * 文件末尾保留了 printf 重定向前的手写格式化实现，默认不参与编译。
 */

#include "impl_stm32_debug_uart.h"
#include "stm32f4xx.h"
#include "stm32f4xx_dma.h"
#include "misc.h"
#include <stdio.h>
#include <string.h>

#define IMPL_DEBUG_UART_BAUDRATE       115200U   /* 调试串口波特率 */

/*
 * [NEW] USART1 RX：DMA 循环接收 + 行缓冲。
 * 使用 DMA2_Stream2 / Channel4（USART1_RX），不占用 CPU 中断，
 * 与 ADC 的 DMA2_Stream0 互不冲突；主循环通过 read_line/read_bytes 取数据。
 * 1024 字节缓冲可容纳一条最大 AA55 帧（约 491 字节）并留出突发余量。
 */
#define IMPL_DEBUG_UART_RX_BUFFER_SIZE 1024U
#define IMPL_DEBUG_UART_LINE_SIZE      96U
#define IMPL_DEBUG_UART_RX_DMA_STREAM  DMA2_Stream2
#define IMPL_DEBUG_UART_RX_DMA_CHANNEL DMA_Channel_4

/*
 * [NEW] USART1 TX：非阻塞发送环 + DMA2_Stream7 / Channel4。
 * 4 KB 环在 115200 波特率下可缓冲约 355 ms 输出；主循环只做 memcpy，
 * 不再轮询 TXE 等待 ~20 ms 的 D 行或 ~30 ms 的 AA55 JSON 帧发完。
 * DMA2_Stream7 当前未被 ADC(Stream0)/DTU RX(Stream1)/调试 RX(Stream2)/DTU TX(Stream6) 占用。
 */
#define IMPL_DEBUG_UART_TX_BUFFER_SIZE 4096U
#define IMPL_DEBUG_UART_TX_DMA_STREAM  DMA2_Stream7
#define IMPL_DEBUG_UART_TX_DMA_CHANNEL DMA_Channel_4

static uint8_t impl_debug_uart_rx_buffer[IMPL_DEBUG_UART_RX_BUFFER_SIZE];
static uint16_t impl_debug_uart_rx_read_pos;
static char impl_debug_uart_rx_line[IMPL_DEBUG_UART_LINE_SIZE];
static uint16_t impl_debug_uart_rx_line_len;

static uint8_t impl_debug_uart_tx_buffer[IMPL_DEBUG_UART_TX_BUFFER_SIZE];
static volatile uint32_t impl_debug_uart_tx_head;
static volatile uint32_t impl_debug_uart_tx_tail;
static volatile uint32_t impl_debug_uart_tx_dma_len;
static volatile uint8_t impl_debug_uart_tx_busy;
static uint8_t impl_debug_uart_tx_ready;

/**
 * @brief 调试串口实现对象。
 *
 * @param base 对外暴露的 platform 调试串口基类对象。
 */
typedef struct {
    platform_debug_uart_t base;
} impl_stm32_debug_uart_t;

static platform_status_t impl_stm32_debug_uart_init(platform_debug_uart_t *uart);
static uint16_t impl_stm32_debug_uart_read_line(platform_debug_uart_t *uart,
                                                char *buf,
                                                uint16_t capacity);
static platform_status_t impl_stm32_debug_uart_write_bytes(platform_debug_uart_t *uart,
                                                           const uint8_t *data,
                                                           uint32_t length);
static uint16_t impl_stm32_debug_uart_read_bytes(platform_debug_uart_t *uart,
                                                 uint8_t *buf,
                                                 uint16_t capacity);
static void impl_stm32_debug_uart_rx_dma_init(void);
static void impl_stm32_debug_uart_tx_dma_init(void);
static uint32_t impl_debug_uart_tx_used(void);
static void impl_debug_uart_tx_kick(void);
static void impl_debug_uart_tx_irq_process(void);

/**
 * @brief 调试串口操作表。
 */
static const platform_debug_uart_ops_t impl_stm32_debug_uart_ops = {
    impl_stm32_debug_uart_init,
    impl_stm32_debug_uart_read_line,
    impl_stm32_debug_uart_write_bytes,
    impl_stm32_debug_uart_read_bytes
};

static impl_stm32_debug_uart_t impl_stm32_debug_uart;

/**
 * @brief 只在第一次使用时绑定 base.ops 和 base.impl。
 */
static void impl_stm32_debug_uart_bind(void)
{
    if (impl_stm32_debug_uart.base.ops == 0) {
        impl_stm32_debug_uart.base.ops = &impl_stm32_debug_uart_ops;
        impl_stm32_debug_uart.base.impl = &impl_stm32_debug_uart;
    }
}

/**
 * @brief 初始化 USART1 作为调试串口。
 *
 * PA9 复用为 USART1_TX，PA10 复用为 USART1_RX，参数为 115200-8-N-1，
 * 无硬件流控。该串口只用于输出遥测，不参与业务数据通路。
 *
 * @param uart platform 调试串口对象，本实现不需要使用。
 * @return PLATFORM_OK 表示初始化完成。
 */
static platform_status_t impl_stm32_debug_uart_init(platform_debug_uart_t *uart)
{
    GPIO_InitTypeDef gpio;
    USART_InitTypeDef usart;

    (void)uart;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOA, ENABLE);
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_USART1, ENABLE);

    gpio.GPIO_Pin = GPIO_Pin_9 | GPIO_Pin_10;
    gpio.GPIO_Mode = GPIO_Mode_AF;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd = GPIO_PuPd_UP;
    GPIO_Init(GPIOA, &gpio);
    GPIO_PinAFConfig(GPIOA, GPIO_PinSource9, GPIO_AF_USART1);
    GPIO_PinAFConfig(GPIOA, GPIO_PinSource10, GPIO_AF_USART1);

    USART_StructInit(&usart);
    usart.USART_BaudRate = IMPL_DEBUG_UART_BAUDRATE;
    usart.USART_WordLength = USART_WordLength_8b;
    usart.USART_StopBits = USART_StopBits_1;
    usart.USART_Parity = USART_Parity_No;
    usart.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    usart.USART_Mode = USART_Mode_Rx | USART_Mode_Tx;
    USART_Init(USART1, &usart);
    USART_Cmd(USART1, ENABLE);

    /* [NEW] 接收方向走 DMA 循环缓冲，供 USART1 指令（步进电机）解析。 */
    impl_stm32_debug_uart_rx_dma_init();
    /* [NEW] 发送方向走 DMA 非阻塞环形缓冲。 */
    impl_stm32_debug_uart_tx_dma_init();

    return PLATFORM_OK;
}

/**
 * @brief 初始化 USART1_RX 的 DMA 循环接收。
 *
 * DMA2_Stream2 / Channel4 对应 USART1_RX；循环模式把接收字节写入
 * impl_debug_uart_rx_buffer，主循环按 NDTR 计算写指针并取行。
 * 该路径不产生每字节中断，不会干扰 ADC 的 DMA2_Stream0。
 */
static void impl_stm32_debug_uart_rx_dma_init(void)
{
    DMA_InitTypeDef dma;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_DMA2, ENABLE);
    DMA_DeInit(IMPL_DEBUG_UART_RX_DMA_STREAM);

    DMA_StructInit(&dma);
    dma.DMA_Channel = IMPL_DEBUG_UART_RX_DMA_CHANNEL;
    dma.DMA_PeripheralBaseAddr = (uint32_t)&(USART1->DR);
    dma.DMA_Memory0BaseAddr = (uint32_t)impl_debug_uart_rx_buffer;
    dma.DMA_DIR = DMA_DIR_PeripheralToMemory;
    dma.DMA_BufferSize = IMPL_DEBUG_UART_RX_BUFFER_SIZE;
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
    DMA_Init(IMPL_DEBUG_UART_RX_DMA_STREAM, &dma);
    DMA_Cmd(IMPL_DEBUG_UART_RX_DMA_STREAM, ENABLE);
    USART_DMACmd(USART1, USART_DMAReq_Rx, ENABLE);

    impl_debug_uart_rx_read_pos = 0U;
    impl_debug_uart_rx_line_len = 0U;
}

/**
 * [NEW] 初始化 USART1_TX 方向：DMA2_Stream7 / Channel4 普通模式。
 *
 * 流在第一次有数据入环时由 impl_debug_uart_tx_kick() 启动；
 * DMA 完成中断里推进 tail 并继续发送下一段，全程不阻塞主循环。
 */
static void impl_stm32_debug_uart_tx_dma_init(void)
{
    DMA_InitTypeDef dma;
    NVIC_InitTypeDef nvic;

    impl_debug_uart_tx_head = 0U;
    impl_debug_uart_tx_tail = 0U;
    impl_debug_uart_tx_dma_len = 0U;
    impl_debug_uart_tx_busy = 0U;
    impl_debug_uart_tx_ready = 0U;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_DMA2, ENABLE);

    DMA_Cmd(IMPL_DEBUG_UART_TX_DMA_STREAM, DISABLE);
    while (DMA_GetCmdStatus(IMPL_DEBUG_UART_TX_DMA_STREAM) != DISABLE) {
    }
    DMA_DeInit(IMPL_DEBUG_UART_TX_DMA_STREAM);
    DMA_ClearFlag(IMPL_DEBUG_UART_TX_DMA_STREAM,
                  DMA_FLAG_TCIF7 | DMA_FLAG_TEIF7 |
                  DMA_FLAG_DMEIF7 | DMA_FLAG_FEIF7);

    DMA_StructInit(&dma);
    dma.DMA_Channel = IMPL_DEBUG_UART_TX_DMA_CHANNEL;
    dma.DMA_PeripheralBaseAddr = (uint32_t)&(USART1->DR);
    dma.DMA_Memory0BaseAddr = (uint32_t)impl_debug_uart_tx_buffer;
    dma.DMA_DIR = DMA_DIR_MemoryToPeripheral;
    dma.DMA_BufferSize = 1U;
    dma.DMA_PeripheralInc = DMA_PeripheralInc_Disable;
    dma.DMA_MemoryInc = DMA_MemoryInc_Enable;
    dma.DMA_PeripheralDataSize = DMA_PeripheralDataSize_Byte;
    dma.DMA_MemoryDataSize = DMA_MemoryDataSize_Byte;
    dma.DMA_Mode = DMA_Mode_Normal;
    dma.DMA_Priority = DMA_Priority_Low;
    dma.DMA_FIFOMode = DMA_FIFOMode_Disable;
    dma.DMA_FIFOThreshold = DMA_FIFOThreshold_HalfFull;
    dma.DMA_MemoryBurst = DMA_MemoryBurst_Single;
    dma.DMA_PeripheralBurst = DMA_PeripheralBurst_Single;
    DMA_Init(IMPL_DEBUG_UART_TX_DMA_STREAM, &dma);
    DMA_ITConfig(IMPL_DEBUG_UART_TX_DMA_STREAM,
                 DMA_IT_TC | DMA_IT_TE | DMA_IT_DME, ENABLE);

    /* 抢占优先级 2，低于 ADC DMA（1），与 USB/TIM6/DTU 同级。 */
    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_2);
    nvic.NVIC_IRQChannel = DMA2_Stream7_IRQn;
    nvic.NVIC_IRQChannelPreemptionPriority = 2U;
    nvic.NVIC_IRQChannelSubPriority = 2U;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);

    USART_DMACmd(USART1, USART_DMAReq_Tx, ENABLE);
    impl_debug_uart_tx_ready = 1U;
}

/**
 * [NEW] 发送环中尚未被 DMA 取走的字节数。
 */
static uint32_t impl_debug_uart_tx_used(void)
{
    uint32_t head = impl_debug_uart_tx_head;
    uint32_t tail = impl_debug_uart_tx_tail;

    if (head >= tail) {
        return head - tail;
    }

    return IMPL_DEBUG_UART_TX_BUFFER_SIZE - (tail - head);
}

/**
 * [NEW] 若 DMA 空闲且环中有数据，则启动下一段连续发送。
 *
 * 调用者可以是主循环（write_bytes）或 DMA 完成中断；tx_busy 保证同一时刻
 * 只有一个 DMA 段在搬运。每次最多发送 tail 到缓冲区末尾的连续一段，
 * 回绕后的剩余部分由下一次完成中断继续发。
 */
static void impl_debug_uart_tx_kick(void)
{
    uint32_t used;
    uint32_t first;

    if ((impl_debug_uart_tx_ready == 0U) || (impl_debug_uart_tx_busy != 0U)) {
        return;
    }

    used = impl_debug_uart_tx_used();
    if (used == 0U) {
        return;
    }

    first = IMPL_DEBUG_UART_TX_BUFFER_SIZE - impl_debug_uart_tx_tail;
    if (first > used) {
        first = used;
    }

    DMA_Cmd(IMPL_DEBUG_UART_TX_DMA_STREAM, DISABLE);
    while (DMA_GetCmdStatus(IMPL_DEBUG_UART_TX_DMA_STREAM) != DISABLE) {
    }
    DMA_ClearFlag(IMPL_DEBUG_UART_TX_DMA_STREAM,
                  DMA_FLAG_TCIF7 | DMA_FLAG_TEIF7 |
                  DMA_FLAG_DMEIF7 | DMA_FLAG_FEIF7);

    DMA_MemoryTargetConfig(IMPL_DEBUG_UART_TX_DMA_STREAM,
                           (uint32_t)&impl_debug_uart_tx_buffer[impl_debug_uart_tx_tail],
                           DMA_Memory_0);
    DMA_SetCurrDataCounter(IMPL_DEBUG_UART_TX_DMA_STREAM, (uint16_t)first);

    impl_debug_uart_tx_dma_len = first;
    impl_debug_uart_tx_busy = 1U;
    DMA_Cmd(IMPL_DEBUG_UART_TX_DMA_STREAM, ENABLE);
}

/**
 * [NEW] DMA2_Stream7 发送完成/错误中断处理。
 */
static void impl_debug_uart_tx_irq_process(void)
{
    uint8_t failed = 0U;

    if (DMA_GetITStatus(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_TEIF7) != RESET) {
        DMA_ClearITPendingBit(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_TEIF7);
        failed = 1U;
    }
    if (DMA_GetITStatus(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_DMEIF7) != RESET) {
        DMA_ClearITPendingBit(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_DMEIF7);
        failed = 1U;
    }
    if (DMA_GetITStatus(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_FEIF7) != RESET) {
        DMA_ClearITPendingBit(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_FEIF7);
        failed = 1U;
    }

    if (failed != 0U) {
        if (impl_debug_uart_tx_busy != 0U) {
            DMA_Cmd(IMPL_DEBUG_UART_TX_DMA_STREAM, DISABLE);
            while (DMA_GetCmdStatus(IMPL_DEBUG_UART_TX_DMA_STREAM) != DISABLE) {
            }
            impl_debug_uart_tx_tail =
                (impl_debug_uart_tx_tail + impl_debug_uart_tx_dma_len) %
                IMPL_DEBUG_UART_TX_BUFFER_SIZE;
            impl_debug_uart_tx_dma_len = 0U;
            impl_debug_uart_tx_busy = 0U;
            impl_debug_uart_tx_kick();
        }
        return;
    }

    if (DMA_GetITStatus(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_TCIF7) != RESET) {
        DMA_ClearITPendingBit(IMPL_DEBUG_UART_TX_DMA_STREAM, DMA_IT_TCIF7);
        if (impl_debug_uart_tx_busy != 0U) {
            DMA_Cmd(IMPL_DEBUG_UART_TX_DMA_STREAM, DISABLE);
            while (DMA_GetCmdStatus(IMPL_DEBUG_UART_TX_DMA_STREAM) != DISABLE) {
            }
            impl_debug_uart_tx_tail =
                (impl_debug_uart_tx_tail + impl_debug_uart_tx_dma_len) %
                IMPL_DEBUG_UART_TX_BUFFER_SIZE;
            impl_debug_uart_tx_dma_len = 0U;
            impl_debug_uart_tx_busy = 0U;
            impl_debug_uart_tx_kick();
        }
    }
}

/**
 * [NEW] 启动文件引用的 DMA2_Stream7 中断入口（USART1_TX）。
 */
void DMA2_Stream7_IRQHandler(void)
{
    impl_debug_uart_tx_irq_process();
}

/**
 * @brief 非阻塞读取一行 USART1 命令（以 '\n' 结束，剔除 '\r'）。
 *
 * @param uart platform 调试串口对象，本实现不使用。
 * @param buf 输出缓冲区。
 * @param capacity 输出缓冲区容量（含结尾 '\0'）。
 * @return 行长度；0 表示当前没有完整行。
 */
static uint16_t impl_stm32_debug_uart_read_line(platform_debug_uart_t *uart,
                                                char *buf,
                                                uint16_t capacity)
{
    uint16_t write_pos;
    uint16_t copy;

    (void)uart;

    if ((buf == 0) || (capacity == 0U)) {
        return 0U;
    }

    write_pos = (uint16_t)(IMPL_DEBUG_UART_RX_BUFFER_SIZE -
                           DMA_GetCurrDataCounter(IMPL_DEBUG_UART_RX_DMA_STREAM));
    if (write_pos >= IMPL_DEBUG_UART_RX_BUFFER_SIZE) {
        write_pos = 0U;
    }

    while (impl_debug_uart_rx_read_pos != write_pos) {
        char ch = (char)impl_debug_uart_rx_buffer[impl_debug_uart_rx_read_pos];

        impl_debug_uart_rx_read_pos =
            (uint16_t)((impl_debug_uart_rx_read_pos + 1U) %
                       IMPL_DEBUG_UART_RX_BUFFER_SIZE);

        if (ch == '\n') {
            copy = impl_debug_uart_rx_line_len;
            if (copy >= capacity) {
                copy = (uint16_t)(capacity - 1U);
            }
            if (copy > 0U) {
                memcpy(buf, impl_debug_uart_rx_line, copy);
            }
            buf[copy] = '\0';
            impl_debug_uart_rx_line_len = 0U;
            return copy;
        }

        if ((ch != '\r') &&
            (impl_debug_uart_rx_line_len + 1U < IMPL_DEBUG_UART_LINE_SIZE)) {
            impl_debug_uart_rx_line[impl_debug_uart_rx_line_len++] = ch;
        }
    }

    return 0U;
}

/**
 * @brief 发送一段原始字节到 USART1（[NEW] 非阻塞：整段入发送环后立即返回）。
 *
 * 与 printf 共用同一发送环，按 FIFO 顺序发出；整段要么全部入环、要么不入环，
 * 保证 AA55 帧不会被截断。环空间不足返回 PLATFORM_BUSY，由 link_service
 * 保留待发缓冲并在下一次 poll 重试。
 *
 * @param uart platform 调试串口对象，本实现不使用。
 * @param data 待发送数据。
 * @param length 字节数。
 * @return PLATFORM_OK 表示已入发送环；PLATFORM_BUSY 表示环空间不足。
 */
static platform_status_t impl_stm32_debug_uart_write_bytes(platform_debug_uart_t *uart,
                                                           const uint8_t *data,
                                                           uint32_t length)
{
    uint32_t used;
    uint32_t free_count;
    uint32_t head;
    uint32_t first;

    (void)uart;

    if ((data == 0) && (length > 0U)) {
        return PLATFORM_INVALID_PARAM;
    }
    if (length == 0U) {
        return PLATFORM_OK;
    }
    if (impl_debug_uart_tx_ready == 0U) {
        return PLATFORM_NOT_READY;
    }
    if (length > (IMPL_DEBUG_UART_TX_BUFFER_SIZE - 1U)) {
        return PLATFORM_INVALID_PARAM;
    }

    used = impl_debug_uart_tx_used();
    free_count = (IMPL_DEBUG_UART_TX_BUFFER_SIZE - 1U) - used;
    if (length > free_count) {
        return PLATFORM_BUSY;
    }

    head = impl_debug_uart_tx_head;
    first = IMPL_DEBUG_UART_TX_BUFFER_SIZE - head;
    if (first > length) {
        first = length;
    }

    memcpy(&impl_debug_uart_tx_buffer[head], data, first);
    if (length > first) {
        memcpy(&impl_debug_uart_tx_buffer[0],
               &data[first],
               length - first);
    }

    head += length;
    if (head >= IMPL_DEBUG_UART_TX_BUFFER_SIZE) {
        head -= IMPL_DEBUG_UART_TX_BUFFER_SIZE;
    }
    /* 等整段拷贝完成后才发布 head，避免 DMA 中断/下一次 kick 读到半段数据。 */
    impl_debug_uart_tx_head = head;

    impl_debug_uart_tx_kick();
    return PLATFORM_OK;
}

/**
 * @brief 非阻塞读取 USART1 接收到的原始字节。
 *
 * 与 read_line 共用同一个 DMA 循环缓冲和读游标；同一时刻只能有一个消费者，
 * 当前项目由 link_service 独占调用。
 *
 * @param uart platform 调试串口对象，本实现不使用。
 * @param buf 输出缓冲区。
 * @param capacity 输出缓冲区容量。
 * @return 实际读出的字节数（0 表示当前无数据）。
 */
static uint16_t impl_stm32_debug_uart_read_bytes(platform_debug_uart_t *uart,
                                                 uint8_t *buf,
                                                 uint16_t capacity)
{
    uint16_t write_pos;
    uint16_t count = 0U;

    (void)uart;

    if ((buf == 0) || (capacity == 0U)) {
        return 0U;
    }

    write_pos = (uint16_t)(IMPL_DEBUG_UART_RX_BUFFER_SIZE -
                           DMA_GetCurrDataCounter(IMPL_DEBUG_UART_RX_DMA_STREAM));
    if (write_pos >= IMPL_DEBUG_UART_RX_BUFFER_SIZE) {
        write_pos = 0U;
    }

    while ((impl_debug_uart_rx_read_pos != write_pos) && (count < capacity)) {
        buf[count++] = impl_debug_uart_rx_buffer[impl_debug_uart_rx_read_pos];
        impl_debug_uart_rx_read_pos =
            (uint16_t)((impl_debug_uart_rx_read_pos + 1U) %
                       IMPL_DEBUG_UART_RX_BUFFER_SIZE);
    }

    return count;
}

/**
 * @brief 将标准库 printf 的输出字符重定向到 USART1（[NEW] 非阻塞）。
 *
 * printf 最终会逐字符调用 fputc；这里复用非阻塞发送环。
 * 环满（或串口尚未初始化）时丢弃该字符而不阻塞主循环，保证 ADC/USB 实时性；
 * 4 KB 环在 115200 下可吸收约 355 ms 的数据，正常 1 Hz 遥测不会填满。
 *
 * @param ch 待发送字符。
 * @param stream 标准库传入的流对象，本工程不使用。
 * @return 原样返回 ch，满足 printf 语义。
 */
int fputc(int ch, FILE *stream)
{
    uint8_t byte = (uint8_t)ch;

    (void)stream;
    (void)impl_stm32_debug_uart_write_bytes(0, &byte, 1U);
    return ch;
}

/**
 * @brief 获取 STM32 调试串口 platform 对象。
 *
 * @return 指向静态 base 对象的指针。
 */
platform_debug_uart_t *impl_stm32_debug_uart_get(void)
{
    impl_stm32_debug_uart_bind();
    return &impl_stm32_debug_uart.base;
}

/* ============================================================================
 * 以下是 printf 重定向前的手写格式化实现，仅作参考保留（默认不编译）。
 *
 * USER_FORMAT = 0 时整段被预处理掉，不影响固件；
 * 改成 1 时才会参与编译，且报告函数需要引用 SERVICE/VENDOR 的类型，
 * 因此相关头文件也放在条件编译内部。
 * ========================================================================== */

#define USER_FORMAT 0        /* 是否启用自定义格式，1 打开，0 关闭 */

#if USER_FORMAT

#include "adc_stream_service.h"
#include "vendor_stm32_encoder_adc.h"

#define APP_DEBUG_LINE_SIZE           320U       /* 单行调试文本的最大长度 */

/**
 * @brief 调试输出使用的定长文本行。
 *
 * 不使用 printf/sprintf，避免引入标准库格式化代码增大 Flash 占用；
 * 所有数字均由 app_debug_line_u32() 手工转成十进制字符。
 *
 * @param data 字符缓冲区。
 * @param length 当前已经写入的字符数。
 */
typedef struct {
    char data[APP_DEBUG_LINE_SIZE];
    uint16_t length;
} app_debug_line_t;

/**
 * @brief 轮询方式向 USART1 发送一段文本。
 *
 * 每次写数据前等待 TXE（发送数据寄存器空）标志，属于阻塞发送；
 * 调试串口数据量很小，不会明显影响主循环。
 *
 * @param data 待发送文本，不要求以 '\0' 结尾。
 * @param length 要发送的字符数。
 */
static void app_debug_uart_write(const char *data, uint16_t length)
{
    uint16_t i;

    for (i = 0U; i < length; i++) {
        while (USART_GetFlagStatus(USART1, USART_FLAG_TXE) == RESET) {
        }
        USART_SendData(USART1, (uint16_t)(uint8_t)data[i]);
    }
}

/**
 * @brief 向调试行追加一个字符串。
 *
 * 超出 APP_DEBUG_LINE_SIZE 的部分会被截断，保证不会越界。
 *
 * @param line 目标调试行。
 * @param text 以 '\0' 结尾的字符串。
 */
static void app_debug_line_text(app_debug_line_t *line, const char *text)
{
    while ((*text != '\0') && (line->length < APP_DEBUG_LINE_SIZE)) {
        line->data[line->length++] = *text++;
    }
}

/**
 * @brief 向调试行追加一个无符号十进制整数。
 *
 * 先把数字逆序写入局部数组，再正向拷入目标行，避免使用 sprintf。
 *
 * @param line 目标调试行。
 * @param value 要输出的无符号整数。
 */
static void app_debug_line_u32(app_debug_line_t *line, uint32_t value)
{
    char reversed[10];
    uint8_t count = 0U;

    do {
        reversed[count++] = (char)('0' + (value % 10U));
        value /= 10U;
    } while ((value != 0U) && (count < sizeof(reversed)));

    while ((count > 0U) && (line->length < APP_DEBUG_LINE_SIZE)) {
        line->data[line->length++] = reversed[--count];
    }
}

/**
 * @brief 向调试行追加一个 " 名称=数值" 字段。
 *
 * 例如 name="rpm"、value=1500 时追加 " rpm=1500"。
 *
 * @param line 目标调试行。
 * @param name 字段名。
 * @param value 字段数值。
 */
static void app_debug_line_field(app_debug_line_t *line,
                                 const char *name,
                                 uint32_t value)
{
    app_debug_line_text(line, " ");
    app_debug_line_text(line, name);
    app_debug_line_text(line, "=");
    app_debug_line_u32(line, value);
}

/**
 * @brief 输出一行采集状态变化事件。
 *
 * @param event 事件名，例如 "START" / "STOP"。
 */
static void app_debug_uart_event(const char *event)
{
    app_debug_line_t line;

    line.length = 0U;
    app_debug_line_text(&line, "EV ");
    app_debug_line_text(&line, event);
    app_debug_line_text(&line, "\r\n");
    app_debug_uart_write(line.data, line.length);
}

/**
 * @brief 输出一行完整的运行指标（"D ..." 调试遥测）。
 *
 * 字段含义（与 README「调试输出」章节一致）：
 *   t  = TIM5 时间戳，单位 us
 *   st = service 状态（0 未初始化 / 1 停止 / 2 采集中 / 3 暂停 / 4 错误）
 *   rpm= 当前转速
 *   h/f= DMA 半满 / 满中断累计次数
 *   n  = 已上送的采样字节总数
 *   nd = DMA 剩余计数（NDTR）
 *   ci/co/c1 = TIM2 捕获状态 / 捕获溢出 / CCR1 捕获值
 *   q/pk= 当前 / 峰值 ADC 队列水位
 *   ub/ue = USB 忙返回次数 / 连续忙段数
 *   p/rs= 因背压暂停 / 恢复采样次数
 *   dr = 丢弃的采样字节数
 *   mn/mx/ls = ADC 最小值 / 最大值 / 最新值
 *   ov = ADC 溢出标志
 *   te/de/fe = DMA 传输 / 直接模式 / FIFO 错误计数
 *   z/zp= Z 相中断次数 / 最近一次周期（us）
 *   hw = 硬件状态位掩码（见下方 hardware_flags 注释）
 *
 * @param adc vendor 层采集诊断快照。
 * @param state service 当前状态。
 * @param service service 层统计信息快照。
 * @param queue_used 当前 ADC 服务队列中的字节数。
 */
static void app_debug_uart_report(const vendor_stm32_encoder_adc_debug_t *adc,
                                  adc_stream_service_state_t state,
                                  const adc_stream_service_stats_t *service,
                                  uint32_t queue_used)
{
    app_debug_line_t line;
    uint32_t hardware_flags = 0U;

    /* hw 位定义：bit0 采集运行 bit1 ADC 使能 bit2 DMA 使能 bit3 TIM2 使能
     *            bit4 PA5(B 相)电平 bit5 已收到 ADC 采样 */
    hardware_flags |= (adc->acquisition_active != 0U) ? 1U : 0U;
    hardware_flags |= (adc->adc_enabled != 0U) ? 2U : 0U;
    hardware_flags |= (adc->dma_enabled != 0U) ? 4U : 0U;
    hardware_flags |= (adc->tim2_enabled != 0U) ? 8U : 0U;
    hardware_flags |= (adc->phase_b_level != 0U) ? 16U : 0U;
    hardware_flags |= (adc->adc_sample_seen != 0U) ? 32U : 0U;

    line.length = 0U;
    app_debug_line_text(&line, "D");
    app_debug_line_field(&line, "t", adc->timestamp_us);
    app_debug_line_field(&line, "st", (uint32_t)state);
    app_debug_line_field(&line, "rpm", adc->rpm);
    app_debug_line_field(&line, "h", adc->dma_half_irq_count);
    app_debug_line_field(&line, "f", adc->dma_full_irq_count);
    app_debug_line_field(&line, "n", adc->samples_emitted);
    app_debug_line_field(&line, "nd", adc->dma_remaining);
    app_debug_line_field(&line, "ci", adc->tim2_capture_seen);
    app_debug_line_field(&line, "co", adc->tim2_capture_overflow);
    app_debug_line_field(&line, "c1", adc->tim2_capture1);
    app_debug_line_field(&line, "q", queue_used);
    app_debug_line_field(&line, "pk", service->adc_queue_peak);
    app_debug_line_field(&line, "ub", service->usb_busy_returns);
    app_debug_line_field(&line, "ue", service->usb_busy_episodes);
    app_debug_line_field(&line, "p", service->adc_pause_count);
    app_debug_line_field(&line, "rs", service->adc_resume_count);
    app_debug_line_field(&line, "dr", service->samples_dropped);
    app_debug_line_field(&line, "mn", adc->adc_min);
    app_debug_line_field(&line, "mx", adc->adc_max);
    app_debug_line_field(&line, "ls", adc->adc_last);
    app_debug_line_field(&line, "ov", adc->adc_overrun);
    app_debug_line_field(&line, "te", adc->dma_transfer_error_count);
    app_debug_line_field(&line, "de", adc->dma_direct_error_count);
    app_debug_line_field(&line, "fe", adc->dma_fifo_error_count);
    app_debug_line_field(&line, "z", adc->z_irq_count);
    app_debug_line_field(&line, "zp", adc->last_z_period_us);
    app_debug_line_field(&line, "hw", hardware_flags);
    app_debug_line_text(&line, "\r\n");
    app_debug_uart_write(line.data, line.length);
}

/**
 * @brief 原手写格式化版本的启动横幅（保留备查）。
 *
 * @param init_status service 初始化返回值。
 */
static void app_debug_uart_boot_line(uint32_t init_status)
{
    app_debug_line_t line;

    line.length = 0U;
    app_debug_line_text(&line, "BOOT uart=115200 service=");
    app_debug_line_u32(&line, init_status);
    app_debug_line_text(&line, " usb=data pa5=trigger pa2=adc pb12=z idle=wfi\r\n");
    app_debug_uart_write(line.data, line.length);
}

#endif /* USER_FORMAT */
