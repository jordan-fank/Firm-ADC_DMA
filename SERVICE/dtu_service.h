/**
 * @file dtu_service.h
 * @brief 服务层：M100MG-C1 状态查询、LBS/GNSS 定位与定位 JSON 回传。
 *
 * 职责：
 *   - 非阻塞地排队发送 config 查询，解析 ssta/csq/netstatus/gpsext/lbsloc；
 *   - 维护位置缓存（GNSS 优先，室内 LBS 回退）；
 *   - 用 YB4G 容器把定位 JSON 经 DTU 透传通道发到服务器，并解析 YBAK；
 *   - 对外只暴露状态快照，不直接操作 USB 或 link_service。
 *
 * 约束：
 *   - 同一时刻只挂起一条 config 命令；
 *   - LBS 最长等待 60 s，期间主循环继续处理 ADC/USB；
 *   - 坐标按字符串保存，避免 float 丢精度；
 *   - 失败时不把旧坐标伪装成“当前有效定位”。
 */

#ifndef DTU_SERVICE_H
#define DTU_SERVICE_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief 定位来源。
 */
typedef enum {
    DTU_SOURCE_NONE = 0,  /**< 无有效定位 */
    DTU_SOURCE_GNSS = 1,  /**< GPSEXT/GNSS */
    DTU_SOURCE_LBS = 2    /**< 基站定位 */
} dtu_location_source_t;

/**
 * @brief 最近一次操作错误码。
 */
typedef enum {
    DTU_ERROR_NONE = 0,
    DTU_ERROR_NOT_READY = 1,
    DTU_ERROR_TIMEOUT = 2,
    DTU_ERROR_PARSE = 3,
    DTU_ERROR_SEND = 4,
    DTU_ERROR_NO_NETWORK = 5,
    DTU_ERROR_NO_FIX = 6,
    DTU_ERROR_UPLOAD = 7
} dtu_service_error_t;

/**
 * @brief 定位 JSON 上传状态。
 */
typedef enum {
    DTU_UPLOAD_IDLE = 0,
    DTU_UPLOAD_WAIT_ACK = 1,
    DTU_UPLOAD_OK = 2,
    DTU_UPLOAD_FAILED = 3
} dtu_upload_state_t;

/**
 * @brief 位置缓存。
 */
typedef struct {
    uint8_t valid;        /**< 是否至少取得过一次有效定位 */
    uint8_t source;       /**< dtu_location_source_t */
    char lon[16];         /**< 经度字符串，不含符号 */
    char lat[16];         /**< 纬度字符串，不含符号 */
    char ew;              /**< E/W，失败时为 '-' */
    char ns;              /**< N/S，失败时为 '-' */
    char gps_time[24];    /**< 预留：GNSS 时间文本 */
    uint32_t fix_ms;      /**< 取得定位时的上电毫秒数 */
    uint32_t seq;         /**< 每次定位查询完成（成功或失败）递增 */
    uint8_t last_error;   /**< 最近一次定位错误码 */
} dtu_location_t;

/**
 * @brief DTU 状态快照。
 */
typedef struct {
    uint8_t ready;            /**< 上电初始化查询已完成 */
    uint8_t network_ready;    /**< ssta=4 且 netstatus=1 */
    uint8_t ssta;             /**< 0~5，0xFF 表示未知 */
    uint8_t netstatus;        /**< 0/1，0xFF 表示未知 */
    int8_t csq;               /**< 0~31，-1 表示未知 */
    uint8_t pending;          /**< 是否有 config 命令等待应答 */
    uint8_t last_error;       /**< 最近错误码 */
    char fwver[24];
    char imei[16];
    char iccid[24];
    dtu_location_t loc;
    uint8_t upload_state;     /**< dtu_upload_state_t */
    uint8_t upload_status;    /**< 服务器 YBAK STATUS；超时为 0xFF */
    uint8_t upload_ack_crc_ok;/**< YBAK CRC 是否正确 */
    uint32_t upload_msg_id;   /**< 最近一次上传的 YB4G MSG_ID */
    uint32_t upload_time_ms;  /**< 最近一次完成时间（上电 ms） */
    uint32_t upload_seq;      /**< 每次上传完成递增 */
    uint32_t status_seq;      /**< 状态字段每次更新递增 */
    uint32_t refresh_seq;     /**< ssta/csq/netstatus 批次完成一次递增 */
} dtu_service_status_t;

/**
 * @brief 初始化 DTU 服务。
 *
 * 只复位状态机，不向 DTU 发送任何命令；上电后由 poll 等待 2.5 s 再查询。
 *
 * @return PLATFORM_OK 表示 DTU 串口对象可用。
 */
platform_status_t dtu_service_init(void);

/**
 * @brief 主循环轮询：读取 USART6、解析应答、推进查询/定位/上传状态机。
 *
 * 本函数不阻塞，LBS 的 60 s 等待由截止时间实现。
 */
void dtu_service_poll(void);

/**
 * @brief 请求尽快刷新一次网络状态（ssta/csq/netstatus）。
 */
void dtu_service_query_now(void);

/**
 * @brief 请求一次定位：优先 gpsext，失败或无效时回退 lbsloc。
 */
void dtu_service_request_location(void);

/**
 * @brief 请求上传当前定位 JSON；没有有效定位时先触发定位。
 */
void dtu_service_request_upload(void);

/**
 * @brief 提交一条 PC 组好的仪器状态 JSON（阶段 2a TELEMETRY 帧），
 * 排队经 YB4G 通道转发给服务器；与定位上传共用同一条通道，互斥排队。
 *
 * @param json 指向 UTF-8 JSON 原文（不含结尾 '\0' 也可，按 length 处理）。
 * @param length JSON 字节数，不能超过 512 字节。
 * @return 1 表示已接受并排队；0 表示长度非法或通道正被占用。
 */
uint8_t dtu_service_submit_telemetry(const uint8_t *json, uint32_t length);

/**
 * @brief 提交一条 MCU 自建的光照 JSON（BH1750 自动上报），排队经 YB4G
 * 通道转发给服务器；与定位/仪器状态共用同一条通道，互斥排队。
 *
 * @param json 指向 UTF-8 JSON 原文。
 * @param length JSON 字节数，不能超过 512 字节。
 * @return 1 表示已接受并排队；0 表示长度非法或通道正被占用。
 */
uint8_t dtu_service_submit_lux(const uint8_t *json, uint32_t length);

/**
 * @brief 获取状态快照。
 *
 * 返回内部静态对象指针，只读；内容在下次 poll 前有效。
 */
const dtu_service_status_t *dtu_service_get_status(void);

/**
 * @brief 取走一次服务器 ACK 事件（供 link_service 转成 SERVER_ACK 帧）。
 *
 * @param status 输出服务器 YBAK STATUS。
 * @param msg_id 输出 MSG_ID。
 * @param crc_ok 输出 YBAK CRC 是否正确。
 * @param source 输出上传来源（0 无 / 1 定位 / 2 仪器状态 / 3 自动光照）。
 * @return 1 表示取到事件；0 表示没有。
 */
uint8_t dtu_service_take_server_ack(uint8_t *status,
                                    uint32_t *msg_id,
                                    uint8_t *crc_ok,
                                    uint8_t *source);

/**
 * @brief 定位来源名称："GNSS" / "LBS" / ""。
 */
const char *dtu_service_source_name(uint8_t source);

#endif
