/**
 * @file stepper_service.c
 * @brief 步进电机 USART1 指令服务：解析 SP 协议并驱动 platform_stepper。
 *
 * 分层位置：APP -> SERVICE(本文件) -> PLATFORM -> IMPLEMENT -> VENDOR。
 *
 * 设计要点：
 *   1. 只读 USART1 的完整 ASCII 行（由 IMPLEMENT 的 DMA 接收缓冲提供）；
 *   2. 命令解析在主循环执行，不在中断里 printf，避免阻塞采样主通路；
 *   3. 状态变化（MOVING/DONE/IDLE）由 poll 检测并推送一行 SP ST；
 *   4. 不触碰 ADC/编码器/USB 数据链路，SP 行只走调试串口。
 */

#include "stepper_service.h"

#include <stdint.h>
#include <stdio.h>

#include "platform_board.h"
#include "platform_stepper.h"

/* 命令行长度的上限；与 IMPLEMENT 的行缓冲保持一致。 */
#define STEPPER_SERVICE_LINE_SIZE 96U

static platform_stepper_t *stepper_service_stepper;
static platform_debug_uart_t *stepper_service_uart;
static platform_stepper_state_t stepper_service_last_state = PLATFORM_STEPPER_IDLE;

/**
 * @brief 跳过前导空格/制表符。
 */
static const char *stepper_service_skip_spaces(const char *p)
{
    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    return p;
}

/**
 * @brief 判断当前位置是否匹配关键字（后面必须是空格、制表符或结束）。
 */
static uint8_t stepper_service_match(const char *p, const char *word)
{
    while (*word != '\0') {
        if (*p != *word) {
            return 0U;
        }
        p++;
        word++;
    }
    return (uint8_t)((*p == '\0') || (*p == ' ') || (*p == '\t'));
}

/**
 * @brief 解析有符号 32 位整数；成功返回 1，并更新 *pp 到数字之后。
 */
static uint8_t stepper_service_parse_i32(const char **pp, int32_t *out)
{
    const char *p = stepper_service_skip_spaces(*pp);
    int64_t value = 0;
    int8_t sign = 1;
    uint8_t any = 0U;

    if (*p == '-') {
        sign = -1;
        p++;
    } else if (*p == '+') {
        p++;
    }

    while ((*p >= '0') && (*p <= '9')) {
        value = (value * 10) + (int64_t)(*p - '0');
        if (value > 2147483648LL) {
            return 0U;
        }
        p++;
        any = 1U;
    }

    if (any == 0U) {
        return 0U;
    }

    value *= sign;
    if ((value > 2147483647LL) || (value < -2147483648LL)) {
        return 0U;
    }

    *out = (int32_t)value;
    *pp = p;
    return 1U;
}

/**
 * @brief 解析无符号 32 位整数；成功返回 1，并更新 *pp 到数字之后。
 */
static uint8_t stepper_service_parse_u32(const char **pp, uint32_t *out)
{
    const char *p = stepper_service_skip_spaces(*pp);
    uint64_t value = 0;
    uint8_t any = 0U;

    while ((*p >= '0') && (*p <= '9')) {
        value = (value * 10) + (uint64_t)(*p - '0');
        if (value > 4294967295ULL) {
            return 0U;
        }
        p++;
        any = 1U;
    }

    if (any == 0U) {
        return 0U;
    }

    *out = (uint32_t)value;
    *pp = p;
    return 1U;
}

/**
 * @brief 输出一行 SP 状态。
 */
static void stepper_service_print_status(void)
{
    platform_stepper_status_t status;

    if (stepper_service_stepper == 0) {
        return;
    }

    stepper_service_stepper->ops->get_status(stepper_service_stepper, &status);
    printf("SP ST st=%u pos=%d rem=%d f=%u\r\n",
           (unsigned)status.state,
           (int)status.position,
           (int)status.remaining,
           (unsigned)status.freq_hz);
}

/**
 * @brief 处理一行 SP 命令。
 */
static void stepper_service_handle_line(const char *line)
{
    const char *p;
    platform_status_t rc;

    if (stepper_service_stepper == 0) {
        return;
    }

    p = stepper_service_skip_spaces(line);
    if ((p[0] != 'S') || (p[1] != 'P')) {
        return;
    }
    p += 2;
    p = stepper_service_skip_spaces(p);

    if (stepper_service_match(p, "PING")) {
        printf("SP PONG\r\n");
        return;
    }

    if (stepper_service_match(p, "POS")) {
        stepper_service_print_status();
        return;
    }

    if (stepper_service_match(p, "ZERO")) {
        stepper_service_stepper->ops->set_position(stepper_service_stepper, 0);
        stepper_service_print_status();
        return;
    }

    if (stepper_service_match(p, "STOP")) {
        rc = stepper_service_stepper->ops->stop(stepper_service_stepper);
        if (rc == PLATFORM_OK) {
            printf("SP OK STOP\r\n");
        } else {
            printf("SP ERR 2\r\n");
        }
        return;
    }

    if (stepper_service_match(p, "MOVE")) {
        int32_t pulses;
        uint32_t freq_hz;
        uint32_t accel_hz_s;

        p += 4; /* 跳过 "MOVE" */
        if ((stepper_service_parse_i32(&p, &pulses) == 0U) ||
            (stepper_service_parse_u32(&p, &freq_hz) == 0U) ||
            (stepper_service_parse_u32(&p, &accel_hz_s) == 0U)) {
            printf("SP ERR 2\r\n");
            return;
        }

        rc = stepper_service_stepper->ops->move(stepper_service_stepper,
                                                pulses, freq_hz, accel_hz_s);
        if (rc == PLATFORM_OK) {
            printf("SP OK MOVE\r\n");
        } else if (rc == PLATFORM_BUSY) {
            printf("SP ERR 3\r\n");
        } else {
            printf("SP ERR 2\r\n");
        }
        return;
    }

    printf("SP ERR 1\r\n");
}

/**
 * @brief 初始化步进电机服务。
 */
void stepper_service_init(void)
{
    const platform_board_t *board = platform_board_get();

    stepper_service_stepper = 0;
    stepper_service_uart = 0;
    stepper_service_last_state = PLATFORM_STEPPER_IDLE;

    if (board == 0) {
        return;
    }

    stepper_service_uart = board->debug_uart;
    if (board->stepper == 0) {
        return;
    }

    stepper_service_stepper = board->stepper;
    (void)stepper_service_stepper->ops->init(stepper_service_stepper);
}

/**
 * @brief 主循环轮询：读命令 + 推送状态变化。
 */
void stepper_service_poll(void)
{
    char line[STEPPER_SERVICE_LINE_SIZE];
    platform_stepper_status_t status;

    if ((stepper_service_stepper == 0) || (stepper_service_uart == 0)) {
        return;
    }

    while (stepper_service_uart->ops->read_line(stepper_service_uart,
                                                line,
                                                (uint16_t)sizeof(line)) > 0U) {
        stepper_service_handle_line(line);
    }

    stepper_service_stepper->ops->get_status(stepper_service_stepper, &status);
    if (status.state != stepper_service_last_state) {
        stepper_service_last_state = status.state;
        stepper_service_print_status();
    }
}
