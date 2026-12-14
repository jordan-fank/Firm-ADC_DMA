/**
 * @file link_service.c
 * @brief 服务层：PC ↔ MCU 的 AA55 分帧、HELLO 握手和 ADC 数据包装。
 *
 * 关键约束：
 *   - 默认 LEGACY：不握手时 USB 上行仍是裸 ADC 字节流；
 *   - 非帧字节交给 adc_stream_service 的旧命令解析器，O/C/E/D/F/R 语义不变；
 *   - HELLO 在采集中返回 ERROR(BUSY)，避免裸字节和帧混流；
 *   - 帧解析只使用固定缓冲，不在中断里解析。
 */

#include "link_service.h"
#include "adc_stream_service.h"
#include "dtu_service.h"
#include "platform_board.h"
#include "platform_time.h"
#include <stdio.h>
#include <string.h>

#define LINK_SERVICE_VERSION            1U
#define LINK_SERVICE_SOF0               0xAAU
#define LINK_SERVICE_SOF1               0x55U
#define LINK_SERVICE_RX_RING_SIZE       4096U
#define LINK_SERVICE_MAX_PAYLOAD        1024U
#define LINK_SERVICE_PARSE_BUF_SIZE     (9U + LINK_SERVICE_MAX_PAYLOAD + 2U)
#define LINK_SERVICE_ADC_FRAME_SIZE     (9U + 512U + 2U)
#define LINK_SERVICE_STATUS_BUF_SIZE    64U
#define LINK_SERVICE_EVENT_BUF_SIZE     768U
#define LINK_SERVICE_EVENT_FRAME_SIZE   (9U + LINK_SERVICE_EVENT_BUF_SIZE + 2U)
#define LINK_SERVICE_EVENT_QUEUE_SIZE   8U

#define LINK_TYPE_HELLO                 0x01U
#define LINK_TYPE_BYE                   0x02U
#define LINK_TYPE_HELLO_ACK             0x81U
#define LINK_TYPE_BYE_ACK               0x82U
#define LINK_TYPE_ADC_DATA              0x10U
#define LINK_TYPE_DTU_QUERY             0x30U
#define LINK_TYPE_DTU_STATUS            0x31U
#define LINK_TYPE_LOCATION_REQ          0x40U
#define LINK_TYPE_LOCATION              0x41U
#define LINK_TYPE_DTU_UPLOAD_REQ        0x42U
#define LINK_TYPE_TELEMETRY             0x32U
#define LINK_TYPE_TELEMETRY_ACK         0x33U
#define LINK_TYPE_SERVER_ACK            0x54U
#define LINK_TYPE_ERROR                 0x7FU

#define LINK_FLAG_ACK                   0x01U
#define LINK_ERR_UNSUPPORTED            1U
#define LINK_ERR_BUSY                   3U

#define LINK_CAP_DTU                    0x01U

#define LINK_DTU_QUERY_TIMEOUT_MS       10000U
#define LINK_LOCATION_QUERY_TIMEOUT_MS  120000U

/**
 * @brief 待发送的 DTU 事件。
 *
 * 只保存语义字段，payload 在真正发送前用最新状态快照组装。
 */
typedef struct {
    uint8_t type;
    uint8_t a;
    uint8_t c;
    uint16_t seq;
    uint32_t b;
} link_service_event_t;

/**
 * @brief link service 运行状态。
 */
typedef struct {
    link_service_mode_t mode;
    platform_byte_stream_t *byte_stream;
    uint8_t rx_ring[LINK_SERVICE_RX_RING_SIZE];
    volatile uint32_t rx_head;
    volatile uint32_t rx_tail;
    uint8_t parse_buf[LINK_SERVICE_PARSE_BUF_SIZE];
    uint32_t parse_len;
    uint32_t parse_total;
    uint8_t adc_frame[LINK_SERVICE_ADC_FRAME_SIZE];
    uint8_t status_buf[LINK_SERVICE_STATUS_BUF_SIZE];
    uint32_t status_len;
    uint8_t status_pending;
    uint16_t adc_seq;
    uint8_t event_buf[LINK_SERVICE_EVENT_BUF_SIZE];
    uint8_t event_frame[LINK_SERVICE_EVENT_FRAME_SIZE];
    link_service_event_t events[LINK_SERVICE_EVENT_QUEUE_SIZE];
    uint8_t event_head;
    uint8_t event_tail;
    volatile uint8_t reset_requested;
    uint8_t dtu_status_req_active;
    uint16_t dtu_status_req_seq;
    uint32_t dtu_status_req_start;
    uint32_t dtu_status_base_seq;
    uint8_t loc_req_active;
    uint16_t loc_req_seq;
    uint32_t loc_req_start;
    uint32_t loc_req_base_seq;
    link_service_stats_t stats;
} link_service_t;

static link_service_t link_service;

static void link_service_rx_callback(platform_byte_stream_t *stream,
                                     const uint8_t *data,
                                     uint32_t length,
                                     void *context);
static void link_service_parse_byte(uint8_t byte);
static void link_service_handle_frame(const uint8_t *frame, uint32_t total);
static void link_service_feed_legacy(uint8_t byte);
static void link_service_queue_event(uint8_t type, uint16_t seq,
                                     uint8_t a, uint32_t b, uint8_t c);
static void link_service_process_dtu(void);
static void link_service_send_pending_event(void);
static uint32_t link_service_build_dtu_status(uint8_t *buf, uint32_t capacity);
static uint32_t link_service_build_location(uint8_t *buf, uint32_t capacity,
                                            uint8_t timeout);
static void link_service_put_le32(uint8_t *dst, uint32_t value);

/**
 * @brief CRC16-CCITT（初值 0xFFFF，多项式 0x1021）。
 */
static uint16_t link_service_crc16(const uint8_t *data, uint32_t length)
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
 * @brief 组一帧 AA55 数据。
 *
 * @return 整帧长度（含 SOF 和 CRC）。
 */
static uint32_t link_service_build_frame(uint8_t *buf,
                                         uint8_t type,
                                         uint8_t flags,
                                         uint16_t seq,
                                         const uint8_t *payload,
                                         uint16_t payload_len)
{
    uint16_t crc;
    uint32_t total = 9U + (uint32_t)payload_len + 2U;

    buf[0] = LINK_SERVICE_SOF0;
    buf[1] = LINK_SERVICE_SOF1;
    buf[2] = LINK_SERVICE_VERSION;
    buf[3] = type;
    buf[4] = flags;
    buf[5] = (uint8_t)(seq & 0xFFU);
    buf[6] = (uint8_t)((seq >> 8) & 0xFFU);
    buf[7] = (uint8_t)(payload_len & 0xFFU);
    buf[8] = (uint8_t)((payload_len >> 8) & 0xFFU);

    if ((payload != 0) && (payload_len > 0U)) {
        memcpy(&buf[9], payload, payload_len);
    }

    /* CRC 覆盖 VER..PAYLOAD，即 SOF 之后的 7 字节头 + payload。 */
    crc = link_service_crc16(&buf[2], 7U + (uint32_t)payload_len);
    buf[9 + payload_len] = (uint8_t)(crc & 0xFFU);
    buf[10 + payload_len] = (uint8_t)((crc >> 8) & 0xFFU);

    return total;
}

/**
 * @brief 把状态帧放入待发缓冲；同一时刻只保留一帧。
 */
static void link_service_queue_status(uint8_t type,
                                      uint8_t flags,
                                      uint16_t seq,
                                      const uint8_t *payload,
                                      uint16_t payload_len)
{
    if (payload_len > 48U) {
        payload_len = 48U;
    }

    link_service.status_len = link_service_build_frame(link_service.status_buf,
                                                       type,
                                                       flags,
                                                       seq,
                                                       payload,
                                                       payload_len);
    link_service.status_pending = 1U;
}

/**
 * @brief 尝试发送待发状态帧；USB BUSY 时保留到下一次 poll。
 */
static void link_service_send_pending_status(void)
{
    platform_status_t status;

    if (link_service.status_pending == 0U) {
        return;
    }

    if ((link_service.byte_stream == 0) ||
        (link_service.byte_stream->ops == 0) ||
        (link_service.byte_stream->ops->send == 0)) {
        return;
    }

    status = link_service.byte_stream->ops->send(link_service.byte_stream,
                                                 link_service.status_buf,
                                                 link_service.status_len);
    if (status == PLATFORM_OK) {
        link_service.status_pending = 0U;
    }
}

/**
 * @brief 把非帧字节交给 ADC 服务的旧命令解析器。
 */
static void link_service_feed_legacy(uint8_t byte)
{
    adc_stream_service_feed_rx(&byte, 1U);
    link_service.stats.legacy_bytes++;
}

/**
 * @brief 计算上电时间差的秒数；时间戳为 0 时返回 -1。
 */
static long link_service_age_s(uint32_t now, uint32_t then)
{
    if (then == 0U) {
        return -1;
    }
    return (long)((now - then) / 1000U);
}

static void link_service_put_le32(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8) & 0xFFU);
    dst[2] = (uint8_t)((value >> 16) & 0xFFU);
    dst[3] = (uint8_t)((value >> 24) & 0xFFU);
}

/**
 * @brief 把一条 DTU 事件放入待发队列。
 */
static void link_service_queue_event(uint8_t type, uint16_t seq,
                                     uint8_t a, uint32_t b, uint8_t c)
{
    uint8_t next = (uint8_t)((link_service.event_head + 1U) %
                             LINK_SERVICE_EVENT_QUEUE_SIZE);

    if (next == link_service.event_tail) {
        link_service.stats.dtu_events_dropped++;
        return;
    }

    link_service.events[link_service.event_head].type = type;
    link_service.events[link_service.event_head].seq = seq;
    link_service.events[link_service.event_head].a = a;
    link_service.events[link_service.event_head].b = b;
    link_service.events[link_service.event_head].c = c;
    link_service.event_head = next;
}

/**
 * @brief 组 DTU_STATUS JSON。
 */
static uint32_t link_service_build_dtu_status(uint8_t *buf, uint32_t capacity)
{
    const dtu_service_status_t *st = dtu_service_get_status();
    uint32_t now = platform_time_get_ms();
    long loc_age;
    long up_age;
    const char *source;
    int written;

    if ((buf == 0) || (capacity == 0U)) {
        return 0U;
    }

    loc_age = link_service_age_s(now,
                                 (st->loc.valid != 0U) ? st->loc.fix_ms : 0U);
    up_age = link_service_age_s(now, st->upload_time_ms);
    source = dtu_service_source_name(st->loc.source);

    written = snprintf((char *)buf, capacity,
                       "{\"v\":1,\"ready\":%u,\"net_ready\":%u,"
                       "\"fw\":\"%s\",\"imei\":\"%s\",\"iccid\":\"%s\","
                       "\"ssta\":%u,\"netstatus\":%u,\"csq\":%d,"
                       "\"pending\":%u,\"err\":%u,"
                       "\"loc\":{\"valid\":%u,\"source\":\"%s\","
                       "\"lon\":\"%s\",\"lat\":\"%s\",\"ew\":\"%c\","
                       "\"ns\":\"%c\",\"age_s\":%ld,\"seq\":%lu,\"err\":%u,"
                       "\"query_ok\":%u},"
                       "\"up\":{\"state\":%u,\"status\":%u,\"msg_id\":%lu,"
                       "\"age_s\":%ld,\"crc_ok\":%u}}",
                       (unsigned)st->ready,
                       (unsigned)st->network_ready,
                       st->fwver, st->imei, st->iccid,
                       (unsigned)st->ssta,
                       (unsigned)st->netstatus,
                       (int)st->csq,
                       (unsigned)st->pending,
                       (unsigned)st->last_error,
                       (unsigned)st->loc.valid,
                       source,
                       st->loc.lon,
                       st->loc.lat,
                       (st->loc.ew != '\0') ? st->loc.ew : '-',
                       (st->loc.ns != '\0') ? st->loc.ns : '-',
                       loc_age,
                       (unsigned long)st->loc.seq,
                       (unsigned)st->loc.last_error,
                       (unsigned)((st->loc.last_error == 0U) ? 1U : 0U),
                       (unsigned)st->upload_state,
                       (unsigned)st->upload_status,
                       (unsigned long)st->upload_msg_id,
                       up_age,
                       (unsigned)st->upload_ack_crc_ok);

    if ((written <= 0) || ((uint32_t)written >= capacity)) {
        return 0U;
    }

    return (uint32_t)written;
}

/**
 * @brief 组 LOCATION JSON。
 */
static uint32_t link_service_build_location(uint8_t *buf, uint32_t capacity,
                                            uint8_t timeout)
{
    const dtu_service_status_t *st = dtu_service_get_status();
    uint32_t now = platform_time_get_ms();
    long age;
    const char *source;
    int written;

    if ((buf == 0) || (capacity == 0U)) {
        return 0U;
    }

    age = link_service_age_s(now,
                             (st->loc.valid != 0U) ? st->loc.fix_ms : 0U);
    source = dtu_service_source_name(st->loc.source);

    written = snprintf((char *)buf, capacity,
                       "{\"v\":1,\"valid\":%u,\"source\":\"%s\","
                       "\"lon\":\"%s\",\"lat\":\"%s\",\"ew\":\"%c\","
                       "\"ns\":\"%c\",\"age_s\":%ld,\"seq\":%lu,"
                       "\"err\":%u,\"query_ok\":%u,\"timeout\":%u}",
                       (unsigned)st->loc.valid,
                       source,
                       st->loc.lon,
                       st->loc.lat,
                       (st->loc.ew != '\0') ? st->loc.ew : '-',
                       (st->loc.ns != '\0') ? st->loc.ns : '-',
                       age,
                       (unsigned long)st->loc.seq,
                       (unsigned)st->loc.last_error,
                       (unsigned)((st->loc.last_error == 0U) ? 1U : 0U),
                       (unsigned)timeout);

    if ((written <= 0) || ((uint32_t)written >= capacity)) {
        return 0U;
    }

    return (uint32_t)written;
}

/**
 * @brief 根据 DTU 请求完成情况和服务器 ACK 生成待发事件。
 */
static void link_service_process_dtu(void)
{
    const dtu_service_status_t *st = dtu_service_get_status();
    uint32_t now = platform_time_get_ms();
    uint8_t ack_status;
    uint32_t ack_msg_id;
    uint8_t ack_crc;
    uint8_t i;

    if ((link_service.dtu_status_req_active != 0U) &&
        ((st->refresh_seq != link_service.dtu_status_base_seq) ||
         ((uint32_t)(now - link_service.dtu_status_req_start) >=
          LINK_DTU_QUERY_TIMEOUT_MS))) {
        link_service_queue_event(LINK_TYPE_DTU_STATUS,
                                 link_service.dtu_status_req_seq,
                                 0U, 0U, 0U);
        link_service.dtu_status_req_active = 0U;
    }

    if ((link_service.loc_req_active != 0U) &&
        ((st->loc.seq != link_service.loc_req_base_seq) ||
         ((uint32_t)(now - link_service.loc_req_start) >=
          LINK_LOCATION_QUERY_TIMEOUT_MS))) {
        uint8_t timeout = (st->loc.seq == link_service.loc_req_base_seq) ?
                          1U : 0U;
        link_service_queue_event(LINK_TYPE_LOCATION,
                                 link_service.loc_req_seq,
                                 timeout, 0U, 0U);
        link_service.loc_req_active = 0U;
    }

    for (i = 0U; i < 4U; i++) {
        if (dtu_service_take_server_ack(&ack_status, &ack_msg_id,
                                        &ack_crc) == 0U) {
            break;
        }
        link_service_queue_event(LINK_TYPE_SERVER_ACK, 0U,
                                 ack_status, ack_msg_id, ack_crc);
    }
}

/**
 * @brief 发送一条待发事件；USB 忙时保留到下一次 poll。
 */
static void link_service_send_pending_event(void)
{
    link_service_event_t *event;
    uint32_t payload_len;
    uint32_t total;
    uint8_t flags = 0U;
    platform_status_t status;

    if (link_service.event_tail == link_service.event_head) {
        return;
    }
    if (link_service.status_pending != 0U) {
        return;
    }
    if ((link_service.byte_stream == 0) ||
        (link_service.byte_stream->ops == 0) ||
        (link_service.byte_stream->ops->send == 0)) {
        return;
    }

    event = &link_service.events[link_service.event_tail];
    payload_len = 0U;

    switch (event->type) {
    case LINK_TYPE_DTU_STATUS:
        payload_len = link_service_build_dtu_status(
            link_service.event_buf, sizeof(link_service.event_buf));
        break;

    case LINK_TYPE_LOCATION:
        payload_len = link_service_build_location(
            link_service.event_buf, sizeof(link_service.event_buf),
            event->a);
        break;

    case LINK_TYPE_SERVER_ACK:
        link_service.event_buf[0] = event->a;
        link_service_put_le32(&link_service.event_buf[1], event->b);
        link_service.event_buf[5] = event->c;
        payload_len = 6U;
        flags = (event->a == 0U) ? LINK_FLAG_ACK : 0U;
        break;

    default:
        break;
    }

    if (payload_len == 0U) {
        link_service.event_tail = (uint8_t)((link_service.event_tail + 1U) %
                                            LINK_SERVICE_EVENT_QUEUE_SIZE);
        link_service.stats.dtu_events_dropped++;
        return;
    }

    total = link_service_build_frame(link_service.event_frame,
                                     event->type,
                                     flags,
                                     event->seq,
                                     link_service.event_buf,
                                     (uint16_t)payload_len);
    status = link_service.byte_stream->ops->send(link_service.byte_stream,
                                                 link_service.event_frame,
                                                 total);
    if (status == PLATFORM_OK) {
        link_service.event_tail = (uint8_t)((link_service.event_tail + 1U) %
                                            LINK_SERVICE_EVENT_QUEUE_SIZE);
        link_service.stats.dtu_events_sent++;
    }
}

/**
 * @brief 处理一帧已经通过 CRC 校验的数据。
 */
static void link_service_handle_frame(const uint8_t *frame, uint32_t total)
{
    uint8_t type = frame[3];
    uint16_t seq = (uint16_t)((uint16_t)frame[5] |
                              ((uint16_t)frame[6] << 8));
    const uint8_t *payload = &frame[9];
    uint16_t payload_len = (uint16_t)((uint16_t)frame[7] |
                                      ((uint16_t)frame[8] << 8));
    adc_stream_service_state_t adc_state;
    const dtu_service_status_t *dtu_status;

    (void)total;
    (void)payload;
    (void)payload_len;

    if (type == LINK_TYPE_HELLO) {
        adc_state = adc_stream_service_get_state();
        if ((adc_state == ADC_STREAM_SERVICE_STREAMING) ||
            (adc_state == ADC_STREAM_SERVICE_PAUSED)) {
            uint8_t error_code = LINK_ERR_BUSY;
            link_service_queue_status(LINK_TYPE_ERROR, 0U, seq,
                                      &error_code, 1U);
            return;
        }

        link_service.mode = LINK_SERVICE_MODE_FRAMED;
        link_service.status_pending = 0U;
        link_service.dtu_status_req_active = 0U;
        link_service.loc_req_active = 0U;
        link_service.event_head = 0U;
        link_service.event_tail = 0U;

        {
            uint8_t ack[4];
            ack[0] = LINK_SERVICE_VERSION;
            ack[1] = LINK_CAP_DTU;
            ack[2] = (uint8_t)'1';
            ack[3] = (uint8_t)'A';
            link_service_queue_status(LINK_TYPE_HELLO_ACK, LINK_FLAG_ACK,
                                      seq, ack, 4U);
        }
        return;
    }

    if (type == LINK_TYPE_BYE) {
        adc_state = adc_stream_service_get_state();
        if ((adc_state == ADC_STREAM_SERVICE_STREAMING) ||
            (adc_state == ADC_STREAM_SERVICE_PAUSED)) {
            uint8_t error_code = LINK_ERR_BUSY;
            link_service_queue_status(LINK_TYPE_ERROR, 0U, seq,
                                      &error_code, 1U);
            return;
        }

        link_service.mode = LINK_SERVICE_MODE_LEGACY;
        link_service.status_pending = 0U;
        link_service.dtu_status_req_active = 0U;
        link_service.loc_req_active = 0U;
        link_service.event_head = 0U;
        link_service.event_tail = 0U;
        link_service_queue_status(LINK_TYPE_BYE_ACK, LINK_FLAG_ACK,
                                  seq, 0, 0U);
        return;
    }

    if (type == LINK_TYPE_DTU_QUERY) {
        dtu_status = dtu_service_get_status();
        dtu_service_query_now();
        link_service.dtu_status_req_seq = seq;
        /* 等完整 ssta->csq->netstatus 批次结束，不因其他状态变化提前回复。 */
        link_service.dtu_status_base_seq = dtu_status->refresh_seq;
        link_service.dtu_status_req_start = platform_time_get_ms();
        link_service.dtu_status_req_active = 1U;
        return;
    }

    if (type == LINK_TYPE_LOCATION_REQ) {
        dtu_status = dtu_service_get_status();
        dtu_service_request_location();
        link_service.loc_req_seq = seq;
        link_service.loc_req_base_seq = dtu_status->loc.seq;
        link_service.loc_req_start = platform_time_get_ms();
        link_service.loc_req_active = 1U;
        return;
    }

    if (type == LINK_TYPE_DTU_UPLOAD_REQ) {
        dtu_service_request_upload();
        return;
    }

    if (type == LINK_TYPE_TELEMETRY) {
        uint8_t accepted = dtu_service_submit_telemetry(payload, payload_len);
        uint8_t ack = (accepted != 0U) ? 0U : 1U;
        link_service_queue_status(LINK_TYPE_TELEMETRY_ACK,
                                  (accepted != 0U) ? LINK_FLAG_ACK : 0U,
                                  seq, &ack, 1U);
        return;
    }

    if (type < 0x80U) {
        uint8_t error_code = LINK_ERR_UNSUPPORTED;
        link_service_queue_status(LINK_TYPE_ERROR, 0U, seq,
                                  &error_code, 1U);
    }
}

/**
 * @brief 按字节喂入帧解析器。
 *
 * 只有在 SOF 开头且完整通过 CRC 的数据才会被当成帧；其余字节在 LEGACY
 * 模式下转给旧命令解析器。
 */
static void link_service_parse_byte(uint8_t byte)
{
    uint32_t payload_len;
    uint16_t crc_rx;
    uint16_t crc_calc;

    if (link_service.parse_len == 0U) {
        if (byte == LINK_SERVICE_SOF0) {
            link_service.parse_buf[0] = byte;
            link_service.parse_len = 1U;
        } else {
            link_service_feed_legacy(byte);
        }
        return;
    }

    if (link_service.parse_len == 1U) {
        if (byte == LINK_SERVICE_SOF1) {
            link_service.parse_buf[1] = byte;
            link_service.parse_len = 2U;
            return;
        }

        /* 不是 AA55：把 AA 和当前字节按旧命令处理。 */
        link_service_feed_legacy(LINK_SERVICE_SOF0);
        if (byte == LINK_SERVICE_SOF0) {
            link_service.parse_buf[0] = byte;
            link_service.parse_len = 1U;
        } else {
            link_service_feed_legacy(byte);
            link_service.parse_len = 0U;
        }
        return;
    }

    if (link_service.parse_len < 9U) {
        link_service.parse_buf[link_service.parse_len] = byte;
        link_service.parse_len++;

        if (link_service.parse_len == 9U) {
            if (link_service.parse_buf[2] != LINK_SERVICE_VERSION) {
                link_service.parse_len = 0U;
                link_service.stats.frames_dropped++;
                return;
            }

            payload_len = (uint32_t)link_service.parse_buf[7] |
                          ((uint32_t)link_service.parse_buf[8] << 8);
            if (payload_len > LINK_SERVICE_MAX_PAYLOAD) {
                link_service.parse_len = 0U;
                link_service.stats.frames_dropped++;
                return;
            }

            link_service.parse_total = 9U + payload_len + 2U;
        }
        return;
    }

    link_service.parse_buf[link_service.parse_len] = byte;
    link_service.parse_len++;
    if (link_service.parse_len < link_service.parse_total) {
        return;
    }

    crc_rx = (uint16_t)link_service.parse_buf[link_service.parse_total - 2U] |
             ((uint16_t)link_service.parse_buf[link_service.parse_total - 1U] << 8);
    crc_calc = link_service_crc16(&link_service.parse_buf[2],
                                  link_service.parse_total - 4U);

    if (crc_rx == crc_calc) {
        link_service.stats.frames_received++;
        link_service_handle_frame(link_service.parse_buf,
                                  link_service.parse_total);
    } else {
        link_service.stats.frames_bad_crc++;
    }

    link_service.parse_len = 0U;
    link_service.parse_total = 0U;
}

/**
 * @brief USB RX 回调：只把字节写入 link RX ring，不在中断里解析。
 */
static void link_service_rx_callback(platform_byte_stream_t *stream,
                                     const uint8_t *data,
                                     uint32_t length,
                                     void *context)
{
    link_service_t *self = (link_service_t *)context;
    uint32_t i;
    uint32_t next;

    (void)stream;

    if ((self == 0) || (data == 0) || (length == 0U)) {
        return;
    }

    for (i = 0U; i < length; i++) {
        next = self->rx_head + 1U;
        if (next >= LINK_SERVICE_RX_RING_SIZE) {
            next = 0U;
        }

        if (next == self->rx_tail) {
            self->stats.rx_dropped += (length - i);
            break;
        }

        self->rx_ring[self->rx_head] = data[i];
        self->rx_head = next;
        self->stats.rx_bytes++;
    }
}

/**
 * @brief 初始化 link service。
 */
platform_status_t link_service_init(void)
{
    const platform_board_t *board = platform_board_get();
    platform_status_t status;

    if ((board == 0) || (board->byte_stream == 0) ||
        (board->byte_stream->ops == 0) ||
        (board->byte_stream->ops->set_rx_callback == 0)) {
        return PLATFORM_NOT_READY;
    }

    memset(&link_service, 0, sizeof(link_service));
    link_service.byte_stream = board->byte_stream;
    link_service.mode = LINK_SERVICE_MODE_LEGACY;

    status = board->byte_stream->ops->set_rx_callback(board->byte_stream,
                                                      link_service_rx_callback,
                                                      &link_service);
    if (status != PLATFORM_OK) {
        return status;
    }

    adc_stream_service_set_tx_handler(link_service_send_adc_data);
    return PLATFORM_OK;
}

/**
 * @brief USB 重新枚举/断开时请求恢复 LEGACY。
 */
void link_service_reset_to_legacy(void)
{
    link_service.reset_requested = 1U;
}

/**
 * @brief 主循环轮询：解析 RX ring 并发送待发状态帧。
 */
void link_service_poll(void)
{
    uint8_t byte;
    uint8_t ack_status;
    uint8_t ack_crc;
    uint32_t ack_msg_id;

    if (link_service.reset_requested != 0U) {
        link_service.reset_requested = 0U;
        link_service.mode = LINK_SERVICE_MODE_LEGACY;
        link_service.status_pending = 0U;
        link_service.dtu_status_req_active = 0U;
        link_service.loc_req_active = 0U;
        link_service.event_head = 0U;
        link_service.event_tail = 0U;
        link_service.parse_len = 0U;
        link_service.parse_total = 0U;
        link_service.rx_head = 0U;
        link_service.rx_tail = 0U;
    }

    while (link_service.rx_tail != link_service.rx_head) {
        byte = link_service.rx_ring[link_service.rx_tail];
        link_service.rx_tail++;
        if (link_service.rx_tail >= LINK_SERVICE_RX_RING_SIZE) {
            link_service.rx_tail = 0U;
        }
        link_service_parse_byte(byte);
    }

    link_service_send_pending_status();

    /*
     * 只有 FRAMED 模式才允许把 DTU_STATUS/LOCATION/SERVER_ACK 写进 USB 流。
     * LEGACY 下这些字节会被旧上位机当成 ADC 采样，绝对不能发送；
     * 同时丢弃 LEGACY 期间产生的服务器 ACK，避免下次握手后补发旧事件。
     */
    if (link_service.mode == LINK_SERVICE_MODE_FRAMED) {
        link_service_process_dtu();
        link_service_send_pending_event();
    } else {
        (void)dtu_service_take_server_ack(&ack_status, &ack_msg_id, &ack_crc);
        link_service.dtu_status_req_active = 0U;
        link_service.loc_req_active = 0U;
        link_service.event_head = 0U;
        link_service.event_tail = 0U;
    }
}

/**
 * @brief ADC 数据发送钩子。
 */
platform_status_t link_service_send_adc_data(const uint8_t *data,
                                            uint32_t length)
{
    platform_status_t status;
    uint32_t total;

    if ((data == 0) && (length > 0U)) {
        return PLATFORM_INVALID_PARAM;
    }

    if ((link_service.byte_stream == 0) ||
        (link_service.byte_stream->ops == 0) ||
        (link_service.byte_stream->ops->send == 0)) {
        return PLATFORM_NOT_READY;
    }

    if (length > 512U) {
        return PLATFORM_INVALID_PARAM;
    }

    if (link_service.mode == LINK_SERVICE_MODE_LEGACY) {
        return link_service.byte_stream->ops->send(link_service.byte_stream,
                                                   data,
                                                   length);
    }

    total = link_service_build_frame(link_service.adc_frame,
                                     LINK_TYPE_ADC_DATA,
                                     0U,
                                     link_service.adc_seq,
                                     data,
                                     (uint16_t)length);
    status = link_service.byte_stream->ops->send(link_service.byte_stream,
                                                 link_service.adc_frame,
                                                 total);
    if (status == PLATFORM_OK) {
        link_service.adc_seq++;
        link_service.stats.tx_adc_bytes += length;
    }

    return status;
}

/**
 * @brief 获取当前链路模式。
 */
link_service_mode_t link_service_get_mode(void)
{
    return link_service.mode;
}

/**
 * @brief 获取链路统计信息快照。
 */
link_service_stats_t link_service_get_stats(void)
{
    return link_service.stats;
}
