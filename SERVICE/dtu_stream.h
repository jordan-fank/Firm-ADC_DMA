/**
 * @file dtu_stream.h
 * @brief 服务层：M100MG-C1 USART6 下行字节流的统一解析。
 *
 * USART6 上会混有 config 命令行应答和服务器透传二进制 ACK：
 *   - 以 `config,` 开头的 CRLF 文本行交给行回调；
 *   - 服务器 YBAK（12 字节）按固定长度解析，不按文本行处理；
 *   - 本模块只做分帧，不判断命令语义，也不发送任何数据。
 */

#ifndef DTU_STREAM_H
#define DTU_STREAM_H

#include <stdint.h>

/** 单行命令应答的最大长度（含结尾 0）。 */
#define DTU_STREAM_LINE_MAX 512U

/** YBAK 固定长度：MAGIC(4)+VER(1)+STATUS(1)+MSG_ID(4)+CRC16(2)。 */
#define DTU_STREAM_YBAK_SIZE 12U

/**
 * @brief 解析统计信息。
 */
typedef struct {
    uint32_t lines;         /**< 已交付的文本行数 */
    uint32_t ybak_ok;       /**< CRC 正确的 YBAK 数 */
    uint32_t ybak_bad_crc;  /**< CRC 错误的 YBAK 数 */
    uint32_t overflows;     /**< 超长文本行被丢弃的次数 */
} dtu_stream_stats_t;

/**
 * @brief 文本行回调。
 *
 * @param line 以 0 结尾、已去掉 CR/LF 的行。
 * @param length 不含结尾 0 的长度。
 * @param context 调用者上下文。
 */
typedef void (*dtu_stream_line_cb_t)(const char *line,
                                     uint32_t length,
                                     void *context);

/**
 * @brief YBAK 回调。
 *
 * @param ver 协议版本。
 * @param status 服务器状态，0 表示成功。
 * @param msg_id 服务器回传的消息 ID（小端解析）。
 * @param crc_ok 1 表示 CRC16 正确；0 表示错误。
 * @param context 调用者上下文。
 */
typedef void (*dtu_stream_ybak_cb_t)(uint8_t ver,
                                     uint8_t status,
                                     uint32_t msg_id,
                                     uint8_t crc_ok,
                                     void *context);

/**
 * @brief 复位解析状态。
 */
void dtu_stream_init(void);

/**
 * @brief 喂入 USART6 收到的字节。
 *
 * 可在主循环中多次调用；半行/半包会保留到下一次调用。
 *
 * @param data 字节缓冲区。
 * @param length 字节数。
 * @param line_cb 文本行回调，可为 0。
 * @param ybak_cb YBAK 回调，可为 0。
 * @param context 传给回调的上下文。
 */
void dtu_stream_feed(const uint8_t *data,
                     uint32_t length,
                     dtu_stream_line_cb_t line_cb,
                     dtu_stream_ybak_cb_t ybak_cb,
                     void *context);

/**
 * @brief 读取解析统计快照。
 *
 * @param stats 输出结构体。
 */
void dtu_stream_get_stats(dtu_stream_stats_t *stats);

#endif
