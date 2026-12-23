/**
 * @file link_service.h
 * @brief 服务层：PC ↔ MCU 的 USART1 控制分帧、模式切换与 DTU 状态上报。
 *
 * 传输约束（2026-12 更新）：
 *   - USB CDC 只负责 ADC 裸字节流上传，不再收发任何控制命令/4G 帧；
 *   - 本服务从 USART1 调试串口读取字节：AA55 帧走 4G/控制协议，
 *     非帧字节中的 O\0/C\0/E\0/D\0 转给 adc_stream_service，
 *     ASCII 文本行转给 light_service（如 LUX TH=500）；
 *   - HELLO/BYE 只切换 4G 事件帧是否允许发送，不再影响 ADC/采集。
 *
 * 阶段 1 新增 PC→MCU 帧：
 *   - 0x30 DTU_QUERY：刷新并回复 DTU_STATUS（0x31，JSON）；
 *   - 0x40 LOCATION_REQ：定位并回复 LOCATION（0x41，JSON）；
 *   - 0x42 DTU_UPLOAD_REQ：上传当前定位，结果以 SERVER_ACK（0x54）回复。
 *
 * 阶段 2a 新增 PC→MCU 帧：
 *   - 0x32 TELEMETRY：PC 组好的仪器状态 JSON，转交 dtu_service 排队经
 *     YB4G 上传；MCU 立即回 0x33 TELEMETRY_ACK（1 字节：0=已排队，
 *     1=忙），最终是否送达服务器仍以 SERVER_ACK（0x54）为准。
 *   - SERVER_ACK 追加第 7 字节来源（0 无 / 1 定位 / 2 仪器状态 / 3 自动光照）。
 */

#ifndef LINK_SERVICE_H
#define LINK_SERVICE_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief USB 链路模式。
 */
typedef enum {
    LINK_SERVICE_MODE_LEGACY = 0,  /**< 裸 ADC 字节流，旧上位机模式 */
    LINK_SERVICE_MODE_FRAMED = 1   /**< AA55 分帧模式 */
} link_service_mode_t;

/**
 * @brief 链路统计信息。
 */
typedef struct {
    uint32_t rx_bytes;        /**< 已写入 link RX ring 的字节数 */
    uint32_t rx_dropped;      /**< link RX ring 满时丢弃的字节数 */
    uint32_t tx_adc_bytes;    /**< FRAMED 模式下已发送的 ADC payload 字节数 */
    uint32_t frames_received; /**< 已成功解析的帧数 */
    uint32_t frames_bad_crc;  /**< CRC 校验失败的帧数 */
    uint32_t frames_dropped;  /**< 长度/版本非法而丢弃的帧数 */
    uint32_t legacy_bytes;    /**< 转交给旧命令解析器的字节数 */
    uint32_t dtu_events_sent; /**< 已发送的 DTU 状态/定位/ACK 帧数 */
    uint32_t dtu_events_dropped; /**< 事件队列满时丢弃的帧数 */
} link_service_stats_t;

/**
 * @brief 初始化 link service，接管 USB RX 回调和 ADC 发送钩子。
 *
 * 必须在 adc_stream_service_init() 之后调用。
 *
 * @return PLATFORM_OK 表示回调注册成功。
 */
platform_status_t link_service_init(void);

/**
 * @brief 请求在下次 poll 恢复 LEGACY 模式。
 *
 * USB 重新枚举/断开时调用，只置位请求标志，实际复位在主循环执行，
 * 避免在 USB 中断里与 link_service_poll() 竞争。
 */
void link_service_reset_to_legacy(void);

/**
 * @brief 主循环轮询：解析 USB 收到的帧，并发送待发状态帧。
 */
void link_service_poll(void);

/**
 * @brief ADC 数据发送钩子。
 *
 * LEGACY 模式直接写原始字节；FRAMED 模式包装成 ADC_DATA 帧。
 * BUSY 时返回 PLATFORM_BUSY，由 adc_stream_service 原样重发同一批数据。
 */
platform_status_t link_service_send_adc_data(const uint8_t *data,
                                            uint32_t length);

/**
 * @brief 获取当前链路模式。
 */
link_service_mode_t link_service_get_mode(void);

/**
 * @brief 获取链路统计信息快照。
 */
link_service_stats_t link_service_get_stats(void);

#endif
