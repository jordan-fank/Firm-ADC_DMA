/**
 * @file dtu_service.c
 * @brief 服务层：M100MG-C1 状态、定位与 YB4G 定位 JSON 上传状态机。
 *
 * 主循环语义：
 *   - dtu_service_poll() 从 USART6 接收环读字节，交给 dtu_stream 分行/分 ACK；
 *   - 同一时刻只挂起一条 config 命令；
 *   - gpsext 失败或无效时自动回退 lbsloc，LBS 最长 60 s 不阻塞主循环；
 *   - 定位成功后组装 YB4G 容器，经 DTU 透传通道发给服务器；
 *   - 只有收到 YBAK 才算服务器收到，超时/NAK 通过状态快照上报。
 */

#include "dtu_service.h"
#include "dtu_stream.h"
#include "platform_board.h"
#include "platform_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DTU_SERVICE_BOOT_DELAY_MS       2500U
#define DTU_SERVICE_CMD_TIMEOUT_MS      3000U
#define DTU_SERVICE_GNSS_TIMEOUT_MS     5000U
#define DTU_SERVICE_LBS_TIMEOUT_MS      60000U
/*
 * config 命令之间留 2 s：阶段 0 实测 DTU 在连续快速查询时会出现空应答，
 * 2–3 s 间隔稳定。该间隔只在主循环计时，不阻塞 ADC/USB。
 */
#define DTU_SERVICE_CMD_GAP_MS          2000U
#define DTU_SERVICE_STATUS_PERIOD_MS    30000U
#define DTU_SERVICE_LOCATION_PERIOD_MS  300000U
#define DTU_SERVICE_UPLOAD_TIMEOUT_MS   10000U
#define DTU_SERVICE_UPLOAD_RETRY_MS     10000U
#define DTU_SERVICE_UPLOAD_RETRY_MAX    1U
#define DTU_SERVICE_RX_CHUNK            256U
#define DTU_SERVICE_RX_BUDGET           1024U
#define DTU_SERVICE_LINE_WORK_SIZE      192U
#define DTU_SERVICE_UPLOAD_BUF_SIZE     768U
#define DTU_SERVICE_YB4G_HEADER_SIZE    46U
#define DTU_SERVICE_TELEMETRY_MAX       512U

/**
 * @brief config 命令编号。
 */
typedef enum {
    DTU_CMD_NONE = 0,
    DTU_CMD_FIRMWAREVER,
    DTU_CMD_IMEI,
    DTU_CMD_ICCID,
    DTU_CMD_CSQ,
    DTU_CMD_SSTA,
    DTU_CMD_NETSTATUS,
    DTU_CMD_GPSEXT,
    DTU_CMD_LBSLOC
} dtu_cmd_t;

/**
 * @brief 定位阶段。
 */
typedef enum {
    DTU_LOC_STAGE_NONE = 0,
    DTU_LOC_STAGE_GPSEXT,
    DTU_LOC_STAGE_LBSLOC
} dtu_loc_stage_t;

/**
 * @brief 当前上传通道正在发送谁的 payload。
 *
 * 定位 JSON（MCU 自建）和 PC 提交的 TELEMETRY JSON 共用同一条
 * YB4G 发送/YBAK 等待通道，同一时刻只允许一个来源占用。
 */
typedef enum {
    DTU_UPLOAD_SOURCE_NONE = 0,
    DTU_UPLOAD_SOURCE_LOCATION,
    DTU_UPLOAD_SOURCE_TELEMETRY,
    DTU_UPLOAD_SOURCE_LUX
} dtu_upload_source_t;

/**
 * @brief 服务内部运行状态。
 */
typedef struct {
    platform_dtu_uart_t *uart;
    dtu_service_status_t status;

    dtu_cmd_t pending;
    dtu_cmd_t retry_cmd;
    uint32_t cmd_sent_ms;
    uint32_t cmd_timeout_ms;
    uint8_t cmd_retries;
    uint8_t retry_pending;
    uint32_t cmd_not_before_ms;

    uint32_t boot_ready_ms;
    uint8_t init_index;
    uint8_t period_index;
    uint8_t force_status;
    uint32_t last_status_ms;

    uint8_t loc_stage;
    uint8_t force_location;
    uint8_t loc_parse_valid;
    uint32_t last_location_ms;

    uint8_t upload_requested;
    uint8_t upload_pending;
    uint8_t upload_reuse_msg_id;
    uint32_t upload_start_ms;
    uint32_t upload_retry_at;
    uint32_t upload_late_until;
    uint8_t upload_retries;
    uint32_t next_msg_id;
    uint8_t upload_source;      /**< dtu_upload_source_t：本次/上次占用通道的来源 */

    /* PC 经 TELEMETRY 帧（0x32）提交的状态 JSON 或 MCU 自动光照 JSON。 */
    uint8_t telemetry_pending;
    uint8_t telemetry_is_lux;
    uint32_t telemetry_len;
    uint8_t telemetry_buf[DTU_SERVICE_TELEMETRY_MAX];

    uint8_t ack_event;
    uint8_t ack_status;
    uint32_t ack_msg_id;
    uint8_t ack_crc_ok;
    uint8_t ack_source;

    uint8_t upload_buf[DTU_SERVICE_UPLOAD_BUF_SIZE];
} dtu_service_t;

static dtu_service_t dtu_service;

static void dtu_service_on_line(const char *line, uint32_t length, void *context);
static void dtu_service_on_ybak(uint8_t ver, uint8_t status,
                                uint32_t msg_id, uint8_t crc_ok, void *context);
static void dtu_service_state_machine(void);

/* ------------------------------------------------------------------------- */
/* 小工具                                                                     */
/* ------------------------------------------------------------------------- */

/**
 * @brief 复制文本并截断到容量内。
 */
static void dtu_service_copy_text(char *dst, uint32_t capacity, const char *src)
{
    uint32_t length;

    if ((dst == 0) || (capacity == 0U)) {
        return;
    }

    if (src == 0) {
        dst[0] = '\0';
        return;
    }

    length = (uint32_t)strlen(src);
    while ((length > 0U) &&
           ((src[length - 1U] == ' ') || (src[length - 1U] == '\t'))) {
        length--;
    }

    if (length >= capacity) {
        length = capacity - 1U;
    }

    memcpy(dst, src, length);
    dst[length] = '\0';
}

/**
 * @brief 取下一个逗号分隔字段。
 */
static char *dtu_service_next_token(char **cursor)
{
    char *start;
    char *comma;

    if ((cursor == 0) || (*cursor == 0)) {
        return 0;
    }

    start = *cursor;
    if (*start == '\0') {
        return 0;
    }

    comma = strchr(start, ',');
    if (comma != 0) {
        *comma = '\0';
        *cursor = comma + 1;
    } else {
        *cursor = 0;
    }

    return start;
}

/**
 * @brief 判断坐标文本是否合法（十进制、可带负号）。
 */
static uint8_t dtu_service_coord_valid(const char *text)
{
    uint32_t i;
    uint8_t digits = 0U;

    if ((text == 0) || (text[0] == '\0')) {
        return 0U;
    }

    for (i = 0U; text[i] != '\0'; i++) {
        if ((text[i] >= '0') && (text[i] <= '9')) {
            digits = 1U;
        } else if (text[i] == '.') {
            continue;
        } else if ((text[i] == '-') && (i == 0U)) {
            continue;
        } else {
            return 0U;
        }
    }

    return digits;
}

/**
 * @brief 去掉负号后保存坐标文本。
 */
static void dtu_service_store_coord(char *dst, uint32_t capacity, const char *src)
{
    if (*src == '-') {
        src++;
    }
    dtu_service_copy_text(dst, capacity, src);
}

/**
 * @brief 解析十进制整数。
 */
static uint8_t dtu_service_parse_int(const char *text, long min, long max,
                                     long *value)
{
    char *end = 0;
    long parsed;

    if ((text == 0) || (text[0] == '\0')) {
        return 0U;
    }

    parsed = strtol(text, &end, 10);
    if (end == text) {
        return 0U;
    }

    while ((*end == ' ') || (*end == '\t')) {
        end++;
    }
    if ((*end != '\0') && (*end != ',')) {
        return 0U;
    }

    if ((parsed < min) || (parsed > max)) {
        return 0U;
    }

    *value = parsed;
    return 1U;
}

/**
 * @brief 刷新 network_ready。
 */
static void dtu_service_update_network(void)
{
    dtu_service.status.network_ready =
        ((dtu_service.status.ssta == 4U) &&
         (dtu_service.status.netstatus == 1U)) ? 1U : 0U;
}

/**
 * @brief 命令名（用于发送 config,get,<name>）。
 */
static const char *dtu_service_cmd_name(dtu_cmd_t cmd)
{
    switch (cmd) {
    case DTU_CMD_FIRMWAREVER: return "firmwarever";
    case DTU_CMD_IMEI:        return "imei";
    case DTU_CMD_ICCID:       return "iccid";
    case DTU_CMD_CSQ:         return "csq";
    case DTU_CMD_SSTA:        return "ssta";
    case DTU_CMD_NETSTATUS:   return "netstatus";
    case DTU_CMD_GPSEXT:      return "gpsext";
    case DTU_CMD_LBSLOC:      return "lbsloc";
    default:                  return "";
    }
}

/**
 * @brief 应答里的命令名；gpsext 的应答名是 gps。
 */
static const char *dtu_service_cmd_response(dtu_cmd_t cmd)
{
    if (cmd == DTU_CMD_GPSEXT) {
        return "gps";
    }
    return dtu_service_cmd_name(cmd);
}

/**
 * @brief 命令对应超时。
 */
static uint32_t dtu_service_cmd_timeout(dtu_cmd_t cmd)
{
    if (cmd == DTU_CMD_GPSEXT) {
        return DTU_SERVICE_GNSS_TIMEOUT_MS;
    }
    if (cmd == DTU_CMD_LBSLOC) {
        return DTU_SERVICE_LBS_TIMEOUT_MS;
    }
    return DTU_SERVICE_CMD_TIMEOUT_MS;
}

/* ------------------------------------------------------------------------- */
/* 发送与完成                                                                 */
/* ------------------------------------------------------------------------- */

/**
 * @brief 发送 config 查询并把命令挂起。
 *
 * @param cmd 命令编号。
 * @param reset_retry 1 表示新命令，清零重试计数；0 表示超时重试。
 * @return 1 表示已写入 DTU 发送环。
 */
static uint8_t dtu_service_start_cmd(dtu_cmd_t cmd, uint8_t reset_retry)
{
    char line[64];
    uint32_t now = platform_time_get_ms();
    platform_status_t status;

    if ((dtu_service.uart == 0) || (dtu_service.uart->ops == 0) ||
        (dtu_service.uart->ops->send == 0)) {
        dtu_service.status.last_error = DTU_ERROR_NOT_READY;
        return 0U;
    }

    if (cmd == DTU_CMD_NETSTATUS) {
        (void)snprintf(line, sizeof(line), "config,get,netstatus,1\r\n");
    } else {
        (void)snprintf(line, sizeof(line), "config,get,%s\r\n",
                       dtu_service_cmd_name(cmd));
    }

    status = dtu_service.uart->ops->send(dtu_service.uart,
                                         (const uint8_t *)line,
                                         (uint32_t)strlen(line));
    if (status != PLATFORM_OK) {
        dtu_service.status.last_error = DTU_ERROR_SEND;
        dtu_service.cmd_not_before_ms = now + DTU_SERVICE_CMD_GAP_MS;
        return 0U;
    }

    if (reset_retry != 0U) {
        dtu_service.cmd_retries = 0U;
    }

    dtu_service.pending = cmd;
    dtu_service.cmd_sent_ms = now;
    dtu_service.cmd_timeout_ms = dtu_service_cmd_timeout(cmd);
    dtu_service.status.pending = 1U;
    return 1U;
}

/**
 * @brief 设置一次成功定位的公共字段。
 */
static void dtu_service_set_fix(uint8_t source, uint32_t now)
{
    dtu_service.status.loc.valid = 1U;
    dtu_service.status.loc.source = source;
    dtu_service.status.loc.fix_ms = now;
    dtu_service.status.loc.last_error = DTU_ERROR_NONE;
    dtu_service.status.loc.gps_time[0] = '\0';
}

/**
 * @brief 定位查询最终完成：更新缓存、触发上传或记录失败。
 *
 * @param ok 1 表示应答格式正确且坐标有效。
 * @param source 定位来源（DTU_SOURCE_GNSS / DTU_SOURCE_LBS）。
 */
static void dtu_service_finish_location(uint8_t ok, uint8_t source)
{
    uint32_t now = platform_time_get_ms();
    uint8_t upload_wanted = dtu_service.upload_requested;

    dtu_service.loc_stage = DTU_LOC_STAGE_NONE;
    dtu_service.force_location = 0U;
    dtu_service.last_location_ms = now;

    if ((ok != 0U) && (dtu_service.loc_parse_valid != 0U)) {
        dtu_service_set_fix(source, now);
        dtu_service.status.loc.last_error = DTU_ERROR_NONE;
        dtu_service.upload_requested = 1U;
        dtu_service.upload_source = DTU_UPLOAD_SOURCE_LOCATION;
        dtu_service.upload_retries = 0U;
        dtu_service.upload_retry_at = now;
        /* 新定位是一次新消息，重试不再复用上一次的 MSG_ID。 */
        dtu_service.upload_reuse_msg_id = 0U;
        dtu_service.status.last_error = DTU_ERROR_NONE;
    } else {
        dtu_service.status.loc.last_error = (ok != 0U) ?
                                           DTU_ERROR_NO_FIX :
                                           DTU_ERROR_TIMEOUT;
        dtu_service.upload_requested = 0U;

        /*
         * PC 明确请求“上传”但定位失败时，回一条 SERVER_ACK(0xFE)，
         * 避免上位机一直等到上传超时。
         */
        if (upload_wanted != 0U) {
            dtu_service.ack_event = 1U;
            dtu_service.ack_status = 0xFEU;
            dtu_service.ack_msg_id = 0U;
            dtu_service.ack_crc_ok = 1U;
        }
    }

    dtu_service.status.loc.seq++;
    dtu_service.status.status_seq++;
}

/**
 * @brief 命令正常结束（收到应答或最终失败）。
 */
static void dtu_service_finish_cmd(dtu_cmd_t cmd, uint8_t ok)
{
    uint32_t now = platform_time_get_ms();

    dtu_service.pending = DTU_CMD_NONE;
    dtu_service.status.pending = 0U;
    dtu_service.cmd_not_before_ms = now + DTU_SERVICE_CMD_GAP_MS;

    if (ok != 0U) {
        dtu_service.status.last_error = DTU_ERROR_NONE;
    }

    switch (cmd) {
    case DTU_CMD_FIRMWAREVER:
    case DTU_CMD_IMEI:
    case DTU_CMD_ICCID:
    case DTU_CMD_CSQ:
    case DTU_CMD_SSTA:
    case DTU_CMD_NETSTATUS:
        if (dtu_service.init_index < 6U) {
            dtu_service.init_index++;
            if (dtu_service.init_index >= 6U) {
                dtu_service.last_status_ms = now;
                dtu_service.period_index = 0U;
            }
            break;
        }

        if (dtu_service.period_index < 3U) {
            dtu_service.period_index++;
            if (dtu_service.period_index >= 3U) {
                dtu_service.last_status_ms = now;
                dtu_service.force_status = 0U;
                dtu_service.period_index = 0U;
                dtu_service.status.refresh_seq++;
                dtu_service.status.status_seq++;
            }
        }
        break;

    case DTU_CMD_GPSEXT:
        if ((ok != 0U) && (dtu_service.loc_parse_valid != 0U)) {
            dtu_service_finish_location(1U, DTU_SOURCE_GNSS);
        } else {
            dtu_service.loc_stage = DTU_LOC_STAGE_LBSLOC;
            dtu_service.status.loc.last_error = (ok != 0U) ?
                                               DTU_ERROR_NO_FIX :
                                               DTU_ERROR_TIMEOUT;
        }
        break;

    case DTU_CMD_LBSLOC:
        dtu_service_finish_location(ok, DTU_SOURCE_LBS);
        break;

    default:
        break;
    }
}

/**
 * @brief 命令超时处理：GNSS/LBS 走定位回退，普通命令最多重试一次。
 */
static void dtu_service_handle_timeout(uint32_t now)
{
    dtu_cmd_t cmd = dtu_service.pending;

    dtu_service.pending = DTU_CMD_NONE;
    dtu_service.status.pending = 0U;
    dtu_service.status.last_error = DTU_ERROR_TIMEOUT;

    if (cmd == DTU_CMD_GPSEXT) {
        dtu_service.loc_stage = DTU_LOC_STAGE_LBSLOC;
        dtu_service.status.loc.last_error = DTU_ERROR_TIMEOUT;
        dtu_service.cmd_not_before_ms = now + DTU_SERVICE_CMD_GAP_MS;
        return;
    }

    if (cmd == DTU_CMD_LBSLOC) {
        dtu_service_finish_location(0U, DTU_SOURCE_LBS);
        dtu_service.cmd_not_before_ms = now + DTU_SERVICE_CMD_GAP_MS;
        return;
    }

    if (dtu_service.cmd_retries < 1U) {
        dtu_service.cmd_retries++;
        dtu_service.retry_cmd = cmd;
        dtu_service.retry_pending = 1U;
        dtu_service.cmd_not_before_ms = now + DTU_SERVICE_CMD_GAP_MS;
        return;
    }

    dtu_service_finish_cmd(cmd, 0U);
}

/* ------------------------------------------------------------------------- */
/* 应答解析                                                                   */
/* ------------------------------------------------------------------------- */

/**
 * @brief 解析 gpsext 的 gps 应答：1,E,lon,N,lat,...
 */
static uint8_t dtu_service_parse_gps(char *args)
{
    /* 主循环专用，不重入；放静态区降低 1 KB 主栈压力。 */
    static char work[DTU_SERVICE_LINE_WORK_SIZE];
    char *cursor = work;
    char *tokens[5];
    uint32_t i;
    long valid = 0;
    char ew;
    char ns;

    dtu_service_copy_text(work, sizeof(work), args);
    for (i = 0U; i < 5U; i++) {
        tokens[i] = dtu_service_next_token(&cursor);
        if (tokens[i] == 0) {
            return 0U;
        }
    }

    if (!dtu_service_parse_int(tokens[0], 0, 1, &valid)) {
        return 0U;
    }

    if (valid == 0) {
        dtu_service.loc_parse_valid = 0U;
        return 1U;
    }

    if ((tokens[1][0] != 'E') && (tokens[1][0] != 'W') &&
        (tokens[1][0] != 'e') && (tokens[1][0] != 'w')) {
        return 0U;
    }
    if ((tokens[3][0] != 'N') && (tokens[3][0] != 'S') &&
        (tokens[3][0] != 'n') && (tokens[3][0] != 's')) {
        return 0U;
    }
    if (!dtu_service_coord_valid(tokens[2]) ||
        !dtu_service_coord_valid(tokens[4])) {
        return 0U;
    }

    dtu_service_store_coord(dtu_service.status.loc.lon,
                            sizeof(dtu_service.status.loc.lon), tokens[2]);
    dtu_service_store_coord(dtu_service.status.loc.lat,
                            sizeof(dtu_service.status.loc.lat), tokens[4]);
    ew = tokens[1][0];
    ns = tokens[3][0];
    dtu_service.status.loc.ew = (ew == 'e') ? 'E' : ((ew == 'w') ? 'W' : ew);
    dtu_service.status.loc.ns = (ns == 'n') ? 'N' : ((ns == 's') ? 'S' : ns);
    dtu_service.loc_parse_valid = 1U;
    return 1U;
}

/**
 * @brief 解析 lbsloc 应答：lon,lat。
 */
static uint8_t dtu_service_parse_lbsloc(char *args)
{
    static char work[DTU_SERVICE_LINE_WORK_SIZE];
    char *cursor = work;
    char *lon;
    char *lat;

    dtu_service_copy_text(work, sizeof(work), args);
    lon = dtu_service_next_token(&cursor);
    lat = dtu_service_next_token(&cursor);
    if ((lon == 0) || (lat == 0)) {
        return 0U;
    }
    if (!dtu_service_coord_valid(lon) || !dtu_service_coord_valid(lat)) {
        return 0U;
    }

    dtu_service.status.loc.ew = (lon[0] == '-') ? 'W' : 'E';
    dtu_service.status.loc.ns = (lat[0] == '-') ? 'S' : 'N';
    dtu_service_store_coord(dtu_service.status.loc.lon,
                            sizeof(dtu_service.status.loc.lon), lon);
    dtu_service_store_coord(dtu_service.status.loc.lat,
                            sizeof(dtu_service.status.loc.lat), lat);
    dtu_service.loc_parse_valid = 1U;
    return 1U;
}

/**
 * @brief 处理一行 config 应答。
 */
static void dtu_service_on_line(const char *line, uint32_t length, void *context)
{
    static char work[DTU_SERVICE_LINE_WORK_SIZE];
    char *p1;
    char *p2;
    char *p3;
    char *key;
    char *result;
    char *args;
    const char *expected;
    dtu_cmd_t cmd;
    long value;
    uint8_t ok = 1U;

    (void)context;

    if ((line == 0) || (length == 0U) ||
        (dtu_service.pending == DTU_CMD_NONE)) {
        return;
    }

    dtu_service_copy_text(work, sizeof(work), line);
    if (strncmp(work, "config,", 7U) != 0) {
        return;
    }

    p1 = strchr(work, ',');
    if (p1 == 0) {
        return;
    }
    p2 = strchr(p1 + 1, ',');
    if (p2 == 0) {
        return;
    }
    p3 = strchr(p2 + 1, ',');

    key = p1 + 1;
    *p2 = '\0';
    result = p2 + 1;
    if (p3 != 0) {
        *p3 = '\0';
        args = p3 + 1;
    } else {
        args = (char *)"";
    }

    cmd = dtu_service.pending;
    expected = dtu_service_cmd_response(cmd);
    if (strcmp(key, expected) != 0) {
        return;
    }

    if (strcmp(result, "ok") != 0) {
        dtu_service.status.last_error = DTU_ERROR_PARSE;
        dtu_service_finish_cmd(cmd, 0U);
        return;
    }

    switch (cmd) {
    case DTU_CMD_FIRMWAREVER:
        dtu_service_copy_text(dtu_service.status.fwver,
                              sizeof(dtu_service.status.fwver), args);
        dtu_service.status.status_seq++;
        break;

    case DTU_CMD_IMEI:
        dtu_service_copy_text(dtu_service.status.imei,
                              sizeof(dtu_service.status.imei), args);
        dtu_service.status.status_seq++;
        break;

    case DTU_CMD_ICCID:
        dtu_service_copy_text(dtu_service.status.iccid,
                              sizeof(dtu_service.status.iccid), args);
        dtu_service.status.status_seq++;
        break;

    case DTU_CMD_CSQ:
        if (dtu_service_parse_int(args, 0, 99, &value)) {
            dtu_service.status.csq = (int8_t)value;
        } else {
            dtu_service.status.csq = -1;
            ok = 0U;
        }
        dtu_service.status.status_seq++;
        break;

    case DTU_CMD_SSTA:
        if (dtu_service_parse_int(args, 0, 5, &value)) {
            dtu_service.status.ssta = (uint8_t)value;
        } else {
            dtu_service.status.ssta = 0xFFU;
            ok = 0U;
        }
        dtu_service_update_network();
        dtu_service.status.status_seq++;
        break;

    case DTU_CMD_NETSTATUS:
        if (dtu_service_parse_int(args, 0, 1, &value)) {
            dtu_service.status.netstatus = (uint8_t)value;
        } else {
            dtu_service.status.netstatus = 0xFFU;
            ok = 0U;
        }
        dtu_service_update_network();
        dtu_service.status.status_seq++;
        break;

    case DTU_CMD_GPSEXT:
        if (!dtu_service_parse_gps(args)) {
            dtu_service.loc_parse_valid = 0U;
            ok = 0U;
        }
        break;

    case DTU_CMD_LBSLOC:
        if (!dtu_service_parse_lbsloc(args)) {
            dtu_service.loc_parse_valid = 0U;
            ok = 0U;
        }
        break;

    default:
        break;
    }

    /*
     * 只要收到任何格式正确的成功应答，就认为 DTU 已响应；
     * 不要求 firmwarever/imei 全部成功，避免离线时状态永远“初始化中”。
     */
    if ((ok != 0U) && (dtu_service.status.ready == 0U)) {
        dtu_service.status.ready = 1U;
        dtu_service.status.status_seq++;
    }

    dtu_service_finish_cmd(cmd, ok);
}

/* ------------------------------------------------------------------------- */
/* YB4G 上传                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * @brief 标准 CRC32（IEEE 802.3，与服务器 zlib.crc32 一致）。
 */
static uint32_t dtu_service_crc32(const uint8_t *data, uint32_t length)
{
    uint32_t crc = 0xFFFFFFFFU;
    uint32_t i;
    uint8_t bit;

    for (i = 0U; i < length; i++) {
        crc ^= (uint32_t)data[i];
        for (bit = 0U; bit < 8U; bit++) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1) ^ 0xEDB88320U;
            } else {
                crc = crc >> 1;
            }
        }
    }

    return crc ^ 0xFFFFFFFFU;
}

static void dtu_service_put_le16(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8) & 0xFFU);
}

static void dtu_service_put_le32(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value & 0xFFU);
    dst[1] = (uint8_t)((value >> 8) & 0xFFU);
    dst[2] = (uint8_t)((value >> 16) & 0xFFU);
    dst[3] = (uint8_t)((value >> 24) & 0xFFU);
}

static void dtu_service_put_le64(uint8_t *dst, uint64_t value)
{
    uint32_t i;

    for (i = 0U; i < 8U; i++) {
        dst[i] = (uint8_t)((value >> (8U * i)) & 0xFFU);
    }
}

/**
 * @brief 组装定位 JSON。
 *
 * 只使用整数和字符串，避免 newlib-nano 的浮点 printf。
 */
static uint32_t dtu_service_build_payload(uint8_t *buf, uint32_t capacity)
{
    const dtu_service_status_t *st = &dtu_service.status;
    uint32_t now = platform_time_get_ms();
    long age_s = -1;
    int written;
    const char *source;

    if ((st->loc.valid != 0U) && (st->loc.fix_ms != 0U)) {
        age_s = (long)((now - st->loc.fix_ms) / 1000U);
    }
    source = dtu_service_source_name(st->loc.source);

    written = snprintf((char *)buf, capacity,
                       "{\"v\":1,\"type\":\"telemetry\",\"dev\":\"YB2511-1\","
                       "\"imei\":\"%s\",\"fw\":\"%s\",\"ts_src\":\"uptime\","
                       "\"ts_ms\":%lu,\"net\":{\"ssta\":%u,\"netstatus\":%u,"
                       "\"csq\":%d},\"loc\":{\"valid\":%u,\"source\":\"%s\","
                       "\"lon\":\"%s\",\"lat\":\"%s\",\"ew\":\"%c\","
                       "\"ns\":\"%c\",\"age_s\":%ld}}",
                       st->imei, st->fwver, (unsigned long)now,
                       (unsigned)st->ssta, (unsigned)st->netstatus,
                       (int)st->csq, (unsigned)st->loc.valid, source,
                       st->loc.lon, st->loc.lat,
                       (st->loc.ew != '\0') ? st->loc.ew : '-',
                       (st->loc.ns != '\0') ? st->loc.ns : '-',
                       age_s);

    if ((written <= 0) || ((uint32_t)written >= capacity)) {
        return 0U;
    }

    return (uint32_t)written;
}

/**
 * @brief 发送一次 YB4G 定位 JSON。
 */
static uint8_t dtu_service_send_upload(void)
{
    uint32_t now = platform_time_get_ms();
    uint32_t payload_len;
    uint32_t msg_id;
    uint32_t total;
    uint32_t id_len;
    uint8_t *buf = dtu_service.upload_buf;
    platform_status_t status;

    if ((dtu_service.uart == 0) || (dtu_service.uart->ops == 0) ||
        (dtu_service.uart->ops->send == 0)) {
        dtu_service.status.last_error = DTU_ERROR_NOT_READY;
        return 0U;
    }

    if (dtu_service.status.imei[0] == '\0') {
        dtu_service.status.last_error = DTU_ERROR_NOT_READY;
        dtu_service.upload_requested = 0U;
        dtu_service.upload_retry_at = now + DTU_SERVICE_UPLOAD_RETRY_MS;
        return 0U;
    }

    if ((dtu_service.upload_source == DTU_UPLOAD_SOURCE_TELEMETRY) ||
        (dtu_service.upload_source == DTU_UPLOAD_SOURCE_LUX)) {
        payload_len = dtu_service.telemetry_len;
        if (payload_len > (DTU_SERVICE_UPLOAD_BUF_SIZE -
                            DTU_SERVICE_YB4G_HEADER_SIZE)) {
            payload_len = DTU_SERVICE_UPLOAD_BUF_SIZE -
                         DTU_SERVICE_YB4G_HEADER_SIZE;
        }
        if (payload_len == 0U) {
            dtu_service.status.last_error = DTU_ERROR_PARSE;
            dtu_service.upload_requested = 0U;
            return 0U;
        }
        memcpy(&buf[DTU_SERVICE_YB4G_HEADER_SIZE],
              dtu_service.telemetry_buf, payload_len);
    } else {
        payload_len = dtu_service_build_payload(
            &buf[DTU_SERVICE_YB4G_HEADER_SIZE],
            DTU_SERVICE_UPLOAD_BUF_SIZE - DTU_SERVICE_YB4G_HEADER_SIZE);
        if (payload_len == 0U) {
            dtu_service.status.last_error = DTU_ERROR_PARSE;
            dtu_service.upload_requested = 0U;
            return 0U;
        }
    }

    /*
     * 超时/服务器 NAK 的重试复用同一 MSG_ID，便于服务器按 MSG_ID 去重；
     * 只有新定位或首次上传才分配新 ID。
     */
    if ((dtu_service.upload_reuse_msg_id != 0U) &&
        (dtu_service.status.upload_msg_id != 0U)) {
        msg_id = dtu_service.status.upload_msg_id;
    } else {
        msg_id = dtu_service.next_msg_id + 1U;
    }

    memset(buf, 0, DTU_SERVICE_YB4G_HEADER_SIZE);
    buf[0] = (uint8_t)'Y';
    buf[1] = (uint8_t)'B';
    buf[2] = (uint8_t)'4';
    buf[3] = (uint8_t)'G';
    buf[4] = 1U;                 /* VER */
    buf[5] = 1U;                 /* TYPE = 遥测 */
    buf[6] = 0U;                 /* FLAGS */
    buf[7] = 0U;                 /* 保留 */
    dtu_service_put_le16(&buf[8], (uint16_t)DTU_SERVICE_YB4G_HEADER_SIZE);
    dtu_service_put_le32(&buf[10], payload_len);
    dtu_service_put_le32(&buf[14],
                         dtu_service_crc32(&buf[DTU_SERVICE_YB4G_HEADER_SIZE],
                                           payload_len));
    dtu_service_put_le32(&buf[18], msg_id);
    dtu_service_put_le64(&buf[22], (uint64_t)now);

    id_len = (uint32_t)strlen(dtu_service.status.imei);
    if (id_len > 15U) {
        id_len = 15U;
    }
    memcpy(&buf[30], dtu_service.status.imei, id_len);

    total = DTU_SERVICE_YB4G_HEADER_SIZE + payload_len;
    status = dtu_service.uart->ops->send(dtu_service.uart, buf, total);
    if (status != PLATFORM_OK) {
        dtu_service.status.last_error = DTU_ERROR_SEND;
        dtu_service.upload_retry_at = now + DTU_SERVICE_UPLOAD_RETRY_MS;
        return 0U;
    }

    if (dtu_service.upload_reuse_msg_id == 0U) {
        dtu_service.next_msg_id = msg_id;
    }
    dtu_service.upload_pending = 1U;
    dtu_service.upload_requested = 0U;
    dtu_service.upload_start_ms = now;
    dtu_service.status.upload_state = DTU_UPLOAD_WAIT_ACK;
    dtu_service.status.upload_status = 0xFFU;
    dtu_service.status.upload_ack_crc_ok = 0U;
    dtu_service.status.upload_msg_id = msg_id;
    dtu_service.status.upload_time_ms = now;
    dtu_service.status.status_seq++;
    return 1U;
}

/**
 * @brief 上传完成（ACK 或超时）时更新状态并留下事件。
 */
static void dtu_service_finish_upload(uint8_t server_status, uint8_t crc_ok,
                                      uint8_t timed_out)
{
    uint32_t now = platform_time_get_ms();

    dtu_service.upload_pending = 0U;
    dtu_service.status.upload_state =
        ((timed_out == 0U) && (crc_ok != 0U) && (server_status == 0U)) ?
        DTU_UPLOAD_OK : DTU_UPLOAD_FAILED;
    dtu_service.status.upload_status = timed_out ? 0xFFU : server_status;
    dtu_service.status.upload_ack_crc_ok = crc_ok;
    dtu_service.status.upload_time_ms = now;
    dtu_service.status.upload_seq++;
    dtu_service.status.status_seq++;
    dtu_service.status.last_error =
        (dtu_service.status.upload_state == DTU_UPLOAD_OK) ?
        DTU_ERROR_NONE : DTU_ERROR_UPLOAD;

    dtu_service.ack_event = 1U;
    dtu_service.ack_status = dtu_service.status.upload_status;
    dtu_service.ack_msg_id = dtu_service.status.upload_msg_id;
    dtu_service.ack_crc_ok = crc_ok;
    dtu_service.ack_source = dtu_service.upload_source;

    if (dtu_service.status.upload_state == DTU_UPLOAD_OK) {
        dtu_service.upload_reuse_msg_id = 0U;
    } else {
        dtu_service.upload_reuse_msg_id = 1U;
        /* 超时后仍保留一小段“迟到 ACK”窗口，避免蜂窝尾延迟误报失败。 */
        dtu_service.upload_late_until = now + DTU_SERVICE_UPLOAD_RETRY_MS;
        if (dtu_service.upload_retries < DTU_SERVICE_UPLOAD_RETRY_MAX) {
            dtu_service.upload_retries++;
            dtu_service.upload_requested = 1U;
            dtu_service.upload_retry_at = now + DTU_SERVICE_UPLOAD_RETRY_MS;
        }
    }
}

/**
 * @brief 服务器 YBAK 回调。
 */
static void dtu_service_on_ybak(uint8_t ver, uint8_t status,
                                uint32_t msg_id, uint8_t crc_ok, void *context)
{
    (void)ver;
    (void)context;

    if (dtu_service.upload_pending != 0U) {
        if (msg_id != dtu_service.status.upload_msg_id) {
            return;
        }
        dtu_service_finish_upload(status, crc_ok, 0U);
        return;
    }

    /*
     * 迟到 ACK：上传刚超时、重试尚未发出时，服务器仍可能回成功。
     * 同一 MSG_ID 且在窗口内则改判成功，并取消待重试标志。
     */
    if ((dtu_service.status.upload_state == DTU_UPLOAD_FAILED) &&
        (dtu_service.status.upload_msg_id != 0U) &&
        (msg_id == dtu_service.status.upload_msg_id) &&
        (crc_ok != 0U) && (status == 0U) &&
        ((int32_t)(platform_time_get_ms() - dtu_service.upload_late_until) < 0)) {
        dtu_service.status.upload_state = DTU_UPLOAD_OK;
        dtu_service.status.upload_status = 0U;
        dtu_service.status.upload_ack_crc_ok = 1U;
        dtu_service.status.upload_time_ms = platform_time_get_ms();
        dtu_service.status.upload_seq++;
        dtu_service.status.status_seq++;
        dtu_service.status.last_error = DTU_ERROR_NONE;
        dtu_service.upload_requested = 0U;
        dtu_service.upload_reuse_msg_id = 0U;
        dtu_service.ack_event = 1U;
        dtu_service.ack_status = 0U;
        dtu_service.ack_msg_id = msg_id;
        dtu_service.ack_crc_ok = 1U;
    }
}

/* ------------------------------------------------------------------------- */
/* 状态机                                                                     */
/* ------------------------------------------------------------------------- */

/**
 * @brief 处理上传 ACK 超时。
 */
static void dtu_service_upload_timeout(uint32_t now)
{
    dtu_service_finish_upload(0xFFU, 0U, 1U);
    dtu_service.upload_start_ms = now;
}

/**
 * @brief 非阻塞状态机。
 */
static void dtu_service_state_machine(void)
{
    uint32_t now = platform_time_get_ms();
    dtu_cmd_t cmd;
    uint8_t started;

    if (now < dtu_service.boot_ready_ms) {
        return;
    }

    if (dtu_service.upload_pending != 0U) {
        if ((uint32_t)(now - dtu_service.upload_start_ms) >=
            DTU_SERVICE_UPLOAD_TIMEOUT_MS) {
            dtu_service_upload_timeout(now);
        }
        return;
    }

    if (dtu_service.pending != DTU_CMD_NONE) {
        if ((uint32_t)(now - dtu_service.cmd_sent_ms) >=
            dtu_service.cmd_timeout_ms) {
            dtu_service_handle_timeout(now);
        }
        return;
    }

    if ((int32_t)(now - dtu_service.cmd_not_before_ms) < 0) {
        return;
    }

    if (dtu_service.retry_pending != 0U) {
        cmd = dtu_service.retry_cmd;
        dtu_service.retry_pending = 0U;
        (void)dtu_service_start_cmd(cmd, 0U);
        return;
    }

    /* 1. 上电初始化查询：firmwarever -> imei -> iccid -> csq -> ssta -> netstatus */
    if (dtu_service.init_index < 6U) {
        switch (dtu_service.init_index) {
        case 0: cmd = DTU_CMD_FIRMWAREVER; break;
        case 1: cmd = DTU_CMD_IMEI;        break;
        case 2: cmd = DTU_CMD_ICCID;       break;
        case 3: cmd = DTU_CMD_CSQ;         break;
        case 4: cmd = DTU_CMD_SSTA;        break;
        default: cmd = DTU_CMD_NETSTATUS;  break;
        }
        (void)dtu_service_start_cmd(cmd, 1U);
        return;
    }

    /* 2. 有定位结果（或遥测重试）优先上传；重试等待期间仍允许快速状态查询。 */
    if ((dtu_service.upload_requested != 0U) &&
        (((dtu_service.upload_source == DTU_UPLOAD_SOURCE_TELEMETRY) ||
          (dtu_service.upload_source == DTU_UPLOAD_SOURCE_LUX)) ||
         (dtu_service.status.loc.valid != 0U)) &&
        ((int32_t)(now - dtu_service.upload_retry_at) >= 0)) {
        (void)dtu_service_send_upload();
        return;
    }

    /* 2b. PC 提交的仪器状态 JSON 或 MCU 自动光照 JSON：通道空闲时立即发送。 */
    if ((dtu_service.telemetry_pending != 0U) &&
        (dtu_service.upload_pending == 0U) &&
        (dtu_service.upload_requested == 0U)) {
        dtu_service.telemetry_pending = 0U;
        dtu_service.upload_source = (dtu_service.telemetry_is_lux != 0U) ?
                                    DTU_UPLOAD_SOURCE_LUX :
                                    DTU_UPLOAD_SOURCE_TELEMETRY;
        dtu_service.upload_requested = 1U;
        dtu_service.upload_retries = 0U;
        dtu_service.upload_retry_at = now;
        dtu_service.upload_reuse_msg_id = 0U;
        (void)dtu_service_send_upload();
        return;
    }

    /* 3. 周期状态：ssta -> csq -> netstatus。 */
    if ((dtu_service.force_status != 0U) ||
        (dtu_service.last_status_ms == 0U) ||
        ((uint32_t)(now - dtu_service.last_status_ms) >=
         DTU_SERVICE_STATUS_PERIOD_MS)) {
        if (dtu_service.period_index == 0U) {
            started = dtu_service_start_cmd(DTU_CMD_SSTA, 1U);
        } else if (dtu_service.period_index == 1U) {
            started = dtu_service_start_cmd(DTU_CMD_CSQ, 1U);
        } else if (dtu_service.period_index == 2U) {
            started = dtu_service_start_cmd(DTU_CMD_NETSTATUS, 1U);
        } else {
            started = 0U;
        }

        if (started != 0U) {
            return;
        }
    }

    /*
     * 上传等待重试时不要启动新的定位，避免把待上传定位挤掉；
     * 没有有效定位（PC 请求上传但先要定位）时继续走下面的定位流程。
     */
    if ((dtu_service.upload_requested != 0U) &&
        ((dtu_service.upload_source == DTU_UPLOAD_SOURCE_TELEMETRY) ||
         (dtu_service.upload_source == DTU_UPLOAD_SOURCE_LUX) ||
         (dtu_service.status.loc.valid != 0U)) &&
        (dtu_service.loc_stage == DTU_LOC_STAGE_NONE)) {
        return;
    }

    /* 4. 定位：首次上电、周期到期或 PC 主动请求。 */
    if (dtu_service.loc_stage == DTU_LOC_STAGE_NONE) {
        if ((dtu_service.force_location != 0U) ||
            (dtu_service.last_location_ms == 0U) ||
            ((uint32_t)(now - dtu_service.last_location_ms) >=
             DTU_SERVICE_LOCATION_PERIOD_MS)) {
            dtu_service.loc_stage = DTU_LOC_STAGE_GPSEXT;
        }
    }

    if (dtu_service.loc_stage == DTU_LOC_STAGE_GPSEXT) {
        (void)dtu_service_start_cmd(DTU_CMD_GPSEXT, 1U);
        return;
    }

    if (dtu_service.loc_stage == DTU_LOC_STAGE_LBSLOC) {
        (void)dtu_service_start_cmd(DTU_CMD_LBSLOC, 1U);
        return;
    }
}

/* ------------------------------------------------------------------------- */
/* 对外接口                                                                   */
/* ------------------------------------------------------------------------- */

/**
 * @brief 初始化 DTU 服务。
 */
platform_status_t dtu_service_init(void)
{
    const platform_board_t *board = platform_board_get();

    memset(&dtu_service, 0, sizeof(dtu_service));

    /* 先填“未知”默认值：即使 DTU 串口对象缺失，link_service 也不会误报 0。 */
    dtu_service.status.ssta = 0xFFU;
    dtu_service.status.netstatus = 0xFFU;
    dtu_service.status.csq = -1;
    dtu_service.status.loc.ew = '-';
    dtu_service.status.loc.ns = '-';
    dtu_service.status.loc.last_error = DTU_ERROR_NONE;
    dtu_service.status.upload_state = DTU_UPLOAD_IDLE;
    dtu_service.status.upload_status = 0xFFU;
    dtu_service.boot_ready_ms = platform_time_get_ms() +
                                DTU_SERVICE_BOOT_DELAY_MS;
    dtu_service.upload_retry_at = dtu_service.boot_ready_ms;
    dtu_stream_init();

    if ((board == 0) || (board->dtu_uart == 0)) {
        return PLATFORM_NOT_READY;
    }

    dtu_service.uart = board->dtu_uart;
    return PLATFORM_OK;
}

/**
 * @brief 主循环轮询。
 */
void dtu_service_poll(void)
{
    /* 主循环专用，不重入；放静态区，避免 256 B 占用本就很紧的主栈。 */
    static uint8_t buf[DTU_SERVICE_RX_CHUNK];
    uint32_t total = 0U;
    uint32_t count;

    if ((dtu_service.uart == 0) || (dtu_service.uart->ops == 0) ||
        (dtu_service.uart->ops->read == 0)) {
        return;
    }

    while (total < DTU_SERVICE_RX_BUDGET) {
        count = dtu_service.uart->ops->read(dtu_service.uart,
                                            buf, sizeof(buf));
        if (count == 0U) {
            break;
        }

        dtu_stream_feed(buf, count, dtu_service_on_line,
                        dtu_service_on_ybak, &dtu_service);
        total += count;
        if (count < sizeof(buf)) {
            break;
        }
    }

    dtu_service_state_machine();
}

/**
 * @brief 请求尽快刷新网络状态。
 */
void dtu_service_query_now(void)
{
    dtu_service.force_status = 1U;
}

/**
 * @brief 请求一次定位。
 */
void dtu_service_request_location(void)
{
    dtu_service.force_location = 1U;
}

/**
 * @brief 请求上传当前定位。
 */
void dtu_service_request_upload(void)
{
    dtu_service.upload_retries = 0U;
    dtu_service.upload_retry_at = platform_time_get_ms();
    dtu_service.upload_source = DTU_UPLOAD_SOURCE_LOCATION;

    if (dtu_service.status.loc.valid != 0U) {
        dtu_service.upload_requested = 1U;
    } else {
        dtu_service.upload_requested = 1U;
        dtu_service.force_location = 1U;
    }
}

/**
 * @brief 获取状态快照。
 */
const dtu_service_status_t *dtu_service_get_status(void)
{
    return &dtu_service.status;
}

/**
 * @brief 提交一条 PC 组好的仪器状态 JSON，排队经 YB4G 通道转发。
 *
 * 只做入队；真正发送在 dtu_service_state_machine() 里与定位上传
 * 互斥排队。通道已被占用（遥测或定位上传进行中）或长度非法时返回 0，
 * 调用方（link_service）据此回 TELEMETRY_ACK(busy)。
 */
static uint8_t dtu_service_submit_json(const uint8_t *json, uint32_t length,
                                       uint8_t is_lux)
{
    if ((json == 0) || (length == 0U) ||
        (length > DTU_SERVICE_TELEMETRY_MAX)) {
        return 0U;
    }

    if ((dtu_service.telemetry_pending != 0U) ||
        (dtu_service.upload_pending != 0U) ||
        (dtu_service.upload_requested != 0U)) {
        return 0U;
    }

    memcpy(dtu_service.telemetry_buf, json, length);
    dtu_service.telemetry_len = length;
    dtu_service.telemetry_is_lux = (is_lux != 0U) ? 1U : 0U;
    dtu_service.telemetry_pending = 1U;
    return 1U;
}

uint8_t dtu_service_submit_telemetry(const uint8_t *json, uint32_t length)
{
    return dtu_service_submit_json(json, length, 0U);
}

uint8_t dtu_service_submit_lux(const uint8_t *json, uint32_t length)
{
    return dtu_service_submit_json(json, length, 1U);
}

/**
 * @brief 取走服务器 ACK 事件。
 */
uint8_t dtu_service_take_server_ack(uint8_t *status,
                                    uint32_t *msg_id,
                                    uint8_t *crc_ok,
                                    uint8_t *source)
{
    if (dtu_service.ack_event == 0U) {
        return 0U;
    }

    if (status != 0) {
        *status = dtu_service.ack_status;
    }
    if (msg_id != 0) {
        *msg_id = dtu_service.ack_msg_id;
    }
    if (crc_ok != 0) {
        *crc_ok = dtu_service.ack_crc_ok;
    }
    if (source != 0) {
        *source = dtu_service.ack_source;
    }

    dtu_service.ack_event = 0U;
    return 1U;
}

/**
 * @brief 定位来源名称。
 */
const char *dtu_service_source_name(uint8_t source)
{
    if (source == DTU_SOURCE_GNSS) {
        return "GNSS";
    }
    if (source == DTU_SOURCE_LBS) {
        return "LBS";
    }
    return "";
}
