/**
 * @file dtu_stream.c
 * @brief 服务层：USART6 下行 config 行 / 服务器 YBAK 的流式解析。
 *
 * 解析原则：
 *   - 文本行以 LF 结束，CR 在行尾去掉；
 *   - 行首遇到 'Y' 时进入 YBAK 候选状态，凑满 12 字节后校验 CRC16；
 *   - 行缓冲溢出时丢弃到下一个 LF，不在中断里解析。
 */

#include "dtu_stream.h"
#include <string.h>

/**
 * @brief 解析器内部状态。
 */
typedef struct {
    char line[DTU_STREAM_LINE_MAX];
    uint32_t line_len;
    uint8_t line_overflow;
    uint8_t ybak[DTU_STREAM_YBAK_SIZE];
    uint32_t ybak_len;
    uint8_t in_ybak;
    dtu_stream_stats_t stats;
} dtu_stream_t;

static dtu_stream_t dtu_stream;

/**
 * @brief CRC16-CCITT（初值 0xFFFF，多项式 0x1021）。
 *
 * 与服务器 YBAK 的 CRC 域一致：覆盖 VER/STATUS/MSG_ID 共 6 字节。
 */
static uint16_t dtu_stream_crc16(const uint8_t *data, uint32_t length)
{
    uint16_t crc = 0xFFFFU;
    uint32_t i;
    uint8_t bit;

    for (i = 0U; i < length; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (bit = 0U; bit < 8U; bit++) {
            if ((crc & 0x8000U) != 0U) {
                crc = (uint16_t)((crc << 1) ^ 0x1021U);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }

    return crc;
}

/**
 * @brief 把一行文本交给上层。
 */
static void dtu_stream_deliver_line(dtu_stream_line_cb_t line_cb, void *context)
{
    uint32_t length;

    if (dtu_stream.line_overflow != 0U) {
        dtu_stream.stats.overflows++;
        dtu_stream.line_len = 0U;
        dtu_stream.line_overflow = 0U;
        return;
    }

    length = dtu_stream.line_len;
    while ((length > 0U) && (dtu_stream.line[length - 1U] == '\r')) {
        length--;
    }

    if (length == 0U) {
        dtu_stream.line_len = 0U;
        return;
    }

    dtu_stream.line[length] = '\0';
    dtu_stream.stats.lines++;
    if (line_cb != 0) {
        line_cb(dtu_stream.line, length, context);
    }
    dtu_stream.line_len = 0U;
}

/**
 * @brief 结束 YBAK 候选并交给上层。
 */
static void dtu_stream_finish_ybak(dtu_stream_ybak_cb_t ybak_cb, void *context)
{
    uint16_t crc_rx;
    uint16_t crc_calc;
    uint8_t crc_ok;
    uint32_t msg_id;

    crc_rx = (uint16_t)dtu_stream.ybak[10] |
             ((uint16_t)dtu_stream.ybak[11] << 8);
    crc_calc = dtu_stream_crc16(&dtu_stream.ybak[4], 6U);
    crc_ok = (crc_rx == crc_calc) ? 1U : 0U;

    if (crc_ok != 0U) {
        dtu_stream.stats.ybak_ok++;
    } else {
        dtu_stream.stats.ybak_bad_crc++;
    }

    msg_id = (uint32_t)dtu_stream.ybak[6] |
             ((uint32_t)dtu_stream.ybak[7] << 8) |
             ((uint32_t)dtu_stream.ybak[8] << 16) |
             ((uint32_t)dtu_stream.ybak[9] << 24);

    if (ybak_cb != 0) {
        ybak_cb(dtu_stream.ybak[4], dtu_stream.ybak[5],
                msg_id, crc_ok, context);
    }

    dtu_stream.in_ybak = 0U;
    dtu_stream.ybak_len = 0U;
}

/**
 * @brief 复位解析状态。
 */
void dtu_stream_init(void)
{
    memset(&dtu_stream, 0, sizeof(dtu_stream));
}

/**
 * @brief 喂入 USART6 字节。
 */
void dtu_stream_feed(const uint8_t *data,
                     uint32_t length,
                     dtu_stream_line_cb_t line_cb,
                     dtu_stream_ybak_cb_t ybak_cb,
                     void *context)
{
    uint32_t i;
    uint8_t byte;

    if ((data == 0) || (length == 0U)) {
        return;
    }

    for (i = 0U; i < length; i++) {
        byte = data[i];

        if (dtu_stream.in_ybak != 0U) {
            dtu_stream.ybak[dtu_stream.ybak_len] = byte;
            dtu_stream.ybak_len++;

            if (dtu_stream.ybak_len == 4U) {
                if (memcmp(dtu_stream.ybak, "YBAK", 4U) != 0) {
                    dtu_stream.in_ybak = 0U;
                    dtu_stream.ybak_len = 0U;
                }
            } else if (dtu_stream.ybak_len >= DTU_STREAM_YBAK_SIZE) {
                dtu_stream_finish_ybak(ybak_cb, context);
            }
            continue;
        }

        if ((dtu_stream.line_len == 0U) && (byte == (uint8_t)'Y')) {
            dtu_stream.ybak[0] = byte;
            dtu_stream.ybak_len = 1U;
            dtu_stream.in_ybak = 1U;
            continue;
        }

        if (byte == (uint8_t)'\n') {
            dtu_stream_deliver_line(line_cb, context);
            continue;
        }

        if ((byte == (uint8_t)'\r') && (dtu_stream.line_len == 0U)) {
            continue;
        }

        if (dtu_stream.line_len < (DTU_STREAM_LINE_MAX - 1U)) {
            dtu_stream.line[dtu_stream.line_len] = (char)byte;
            dtu_stream.line_len++;
        } else {
            dtu_stream.line_overflow = 1U;
        }
    }
}

/**
 * @brief 读取解析统计快照。
 */
void dtu_stream_get_stats(dtu_stream_stats_t *stats)
{
    if (stats == 0) {
        return;
    }

    *stats = dtu_stream.stats;
}
