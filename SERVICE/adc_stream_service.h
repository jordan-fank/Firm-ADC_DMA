/**
 * @file adc_stream_service.h
 * @brief 服务层对外接口：ADC 数据流的启动、停止、轮询与状态查询。
 *
 * 上层（APP）只需要包含本头文件，不感知 USB CDC、ADC/DMA 等硬件细节。
 */

#ifndef ADC_STREAM_SERVICE_H
#define ADC_STREAM_SERVICE_H

#include <stdint.h>
#include "platform_status.h"

/**
 * @brief ADC 数据流服务状态。
 */
typedef enum {
    ADC_STREAM_SERVICE_UNINIT = 0,
    ADC_STREAM_SERVICE_STOPPED,
    ADC_STREAM_SERVICE_STREAMING,
    ADC_STREAM_SERVICE_PAUSED,
    ADC_STREAM_SERVICE_ERROR
} adc_stream_service_state_t;

/**
 * @brief ADC 数据流服务统计信息。
 *
 * @param samples_sent 已经成功写入 USB 发送环形缓冲区的 ADC 字节数。
 * @param samples_dropped ADC service 队列满时丢弃的采样字节数。
 * @param commands_received 已解析并执行的上位机命令数量。
 * @param usb_busy_returns USB 发送返回 BUSY 的累计次数。
 * @param usb_busy_episodes 连续 BUSY 的段数（从第一次 BUSY 到恢复成功算一段）。
 * @param adc_pause_count 因背压暂停 ADC 采样的次数。
 * @param adc_resume_count 背压解除后恢复 ADC 采样的次数。
 * @param adc_queue_peak ADC 服务队列的历史最高水位（字节）。
 */
typedef struct {
    uint32_t samples_sent;
    uint32_t samples_dropped;
    uint32_t commands_received;
    uint32_t usb_busy_returns;
    uint32_t usb_busy_episodes;
    uint32_t adc_pause_count;
    uint32_t adc_resume_count;
    uint32_t adc_queue_peak;
    uint32_t session_id;     /* SID 命令，仅对下一次采集生效 */
    uint32_t adler32;        /* 成功提交给 USB 的字节，初值 1 */
} adc_stream_service_stats_t;

/**
 * @brief ADC 数据发送钩子。
 *
 * 默认不使用（直接写 USB 字节流）；link_service 初始化时接管发送，
 * 以便在 FRAMED 模式下把 ADC 数据包进 ADC_DATA 帧。
 *
 * @param data 待发送的 ADC 字节。
 * @param length 字节数，最大 512。
 * @return PLATFORM_OK 表示已写入底层发送环；PLATFORM_BUSY 表示需要重试。
 */
typedef platform_status_t (*adc_stream_service_tx_handler_t)(const uint8_t *data,
                                                             uint32_t length);

/**
 * @brief 初始化 ADC 数据流服务及其依赖的 platform 对象。
 *
 * @return PLATFORM_OK 表示 USB、字节流、ADC 采样流全部初始化成功。
 */
platform_status_t adc_stream_service_init(void);

/* 仅启用 SID 时回调。开始时记录基准，结束时等待 CDC 和调试口排空。 */
enum { ADC_REPORT_END = 0, ADC_REPORT_START = 1, ADC_REPORT_REPLAY = 2 };
typedef platform_status_t (*adc_capture_report_t)(uint8_t action,
                                                  const adc_stream_service_stats_t *stats);
void adc_stream_service_set_report_handler(adc_capture_report_t report);

/**
 * @brief service 层轮询入口。
 *
 * 主循环需要持续调用它，用于处理 USB 接收命令、ADC 队列发送和转速帧更新。
 */
void adc_stream_service_poll(void);

/**
 * @brief 开始编码器触发 ADC 采样并清空本地发送队列。
 *
 * @return PLATFORM_OK 表示底层采样流已经进入运行状态。
 */
platform_status_t adc_stream_service_start(void);

/**
 * @brief 停止底层 ADC 采样。
 *
 * stop 只阻止新的采样，service 仍会在 poll 中继续发送队列里已经缓存的数据。
 *
 * @return PLATFORM_OK 表示底层采样流已经停止。
 */
platform_status_t adc_stream_service_stop(void);

/**
 * @brief 获取 ADC 数据流服务当前状态。
 *
 * @return 当前 service 状态。
 */
adc_stream_service_state_t adc_stream_service_get_state(void);

/**
 * @brief 获取 ADC 数据流服务统计信息快照。
 *
 * @return 当前统计计数的值拷贝。
 */
adc_stream_service_stats_t adc_stream_service_get_stats(void);

/**
 * @brief 获取 ADC 服务队列中当前等待发送的字节数。
 *
 * @return 队列中尚未写入 USB 的 ADC 字节数。
 */
uint32_t adc_stream_service_get_queue_used(void);

/**
 * @brief 判断 CPU 是否可以进入 Sleep（USB 保持供电）。
 *
 * @return 1 表示队列和命令都已处理完，可以睡眠；0 表示仍需继续轮询。
 */
uint8_t adc_stream_service_can_sleep(void);

/**
 * @brief 把 USB 收到的字节转交给 ADC 服务的旧命令解析器。
 *
 * link_service 接管 USB RX 回调后，非 AA55 帧字节通过本函数进入原来的
 * O/C/E/D/F/R 命令队列，保证 LEGACY 模式行为不变。
 *
 * @param data 收到的字节。
 * @param length 字节数。
 */
void adc_stream_service_feed_rx(const uint8_t *data, uint32_t length);

/**
 * @brief 设置 ADC 数据发送钩子。
 *
 * @param handler 发送钩子；传 0 恢复默认的直写 USB 字节流。
 */
void adc_stream_service_set_tx_handler(adc_stream_service_tx_handler_t handler);

/**
 * [NEW] 解析 USART1 文本行中的每转采样点数命令："PPR 2000" / "PPR 4000"。
 *
 * 仅未采集状态生效；上电默认 4000。结果通过 D/RPM 行的 ppr= 字段确认。
 *
 * @param line 以 '\0' 结尾的文本行（不含 CR/LF）。
 */
void adc_stream_service_handle_uart_line(const char *line);

/**
 * [NEW] 获取当前每转采样点数（4000 或 2000）。
 */
uint16_t adc_stream_service_get_points_per_rev(void);

#endif
