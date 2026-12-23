/**
 * @file light_service.c
 * @brief 服务层：BH1750 光照采样、阈值报警、启动音乐与自动云端上报。
 */

#include "light_service.h"

#include <stdio.h>
#include <string.h>

#include "dtu_service.h"
#include "platform_board.h"
#include "platform_time.h"

#define LIGHT_SERVICE_DEFAULT_THRESHOLD_LX    500U
#define LIGHT_SERVICE_SAMPLE_PERIOD_MS        500U
#define LIGHT_SERVICE_REPORT_PERIOD_MS        1000U
#define LIGHT_SERVICE_SENSOR_WAIT_MS          200U   /* BH1750 首次转换时间 */
#define LIGHT_SERVICE_SENSOR_RETRY_MS         1000U
#define LIGHT_SERVICE_CLOUD_PERIOD_MS         60000U
#define LIGHT_SERVICE_CLOUD_RETRY_MS          5000U

/**
 * @brief 启动音乐音符：鸣响时长 + 静音间隔（毫秒）。
 */
typedef struct {
    uint16_t on_ms;
    uint16_t off_ms;
} light_service_note_t;

/* 短-短-短-长 的节奏型启动旋律，适用于固定音调的有源蜂鸣器。 */
static const light_service_note_t light_service_melody[] = {
    { 150U, 100U },
    { 150U, 100U },
    { 150U, 150U },
    { 450U, 150U }
};

#define LIGHT_SERVICE_MELODY_COUNT \
    ((uint8_t)(sizeof(light_service_melody) / sizeof(light_service_melody[0])))

/**
 * @brief 光照服务内部运行状态。
 */
typedef struct {
    platform_light_sensor_t *sensor;
    platform_buzzer_t *buzzer;
    light_service_status_t status;
    uint8_t buzzer_output;
    uint8_t cloud_enabled;
    uint32_t last_sample_ms;
    uint32_t last_report_ms;
    uint32_t last_init_ms;
    uint32_t sensor_wait_until_ms;
    uint32_t last_cloud_try_ms;
    uint32_t last_cloud_ok_ms;
    uint8_t sensor_ready;
    /* 启动音乐状态机 */
    uint8_t melody_active;
    uint8_t melody_index;
    uint8_t melody_phase_on;
    uint32_t melody_deadline_ms;
} light_service_t;

static light_service_t light_service;

/**
 * @brief 当前应输出的蜂鸣器逻辑状态（1=响，0=静音）。
 */
static uint8_t light_service_desired_buzzer(void)
{
    if (light_service.melody_active != 0U) {
        return light_service.melody_phase_on;
    }
    return light_service.status.alarm;
}

/**
 * @brief 把期望状态写入蜂鸣器；只在状态变化时写 GPIO。
 */
static void light_service_apply_buzzer(void)
{
    uint8_t desired = light_service_desired_buzzer();

    if (desired == light_service.buzzer_output) {
        return;
    }
    light_service.buzzer_output = desired;
    if ((light_service.buzzer != 0) && (light_service.buzzer->ops != 0) &&
        (light_service.buzzer->ops->set != 0)) {
        light_service.buzzer->ops->set(light_service.buzzer, desired);
    }
}

/**
 * @brief 启动一次启动音乐播放。
 */
static void light_service_melody_start(uint32_t now)
{
    light_service.melody_active = 1U;
    light_service.melody_index = 0U;
    light_service.melody_phase_on = 1U;
    light_service.melody_deadline_ms =
        now + (uint32_t)light_service_melody[0].on_ms;
}

/**
 * @brief 非阻塞推进启动音乐状态机。
 */
static void light_service_melody_poll(uint32_t now)
{
    const light_service_note_t *note;

    if (light_service.melody_active == 0U) {
        return;
    }
    if ((int32_t)(now - light_service.melody_deadline_ms) < 0) {
        return;
    }

    note = &light_service_melody[light_service.melody_index];
    if (light_service.melody_phase_on != 0U) {
        /* 鸣响结束 -> 进入静音间隔。 */
        light_service.melody_phase_on = 0U;
        light_service.melody_deadline_ms = now + (uint32_t)note->off_ms;
    } else {
        /* 静音结束 -> 进入下一个音符或结束音乐。 */
        light_service.melody_index++;
        if (light_service.melody_index >= LIGHT_SERVICE_MELODY_COUNT) {
            light_service.melody_active = 0U;
        } else {
            light_service.melody_phase_on = 1U;
            light_service.melody_deadline_ms =
                now + (uint32_t)light_service_melody[light_service.melody_index].on_ms;
        }
    }
    light_service_apply_buzzer();
}

/**
 * @brief 根据最新 lux/阈值重新评估报警状态。
 */
static void light_service_evaluate_alarm(void)
{
    uint8_t alarm = 0U;

    if ((light_service.status.ok != 0U) &&
        (light_service.status.threshold != 0U) &&
        (light_service.status.lux > light_service.status.threshold)) {
        alarm = 1U;
    }
    light_service.status.alarm = alarm;
}

/**
 * @brief 尝试初始化/重新初始化 BH1750。
 */
static void light_service_try_sensor_init(uint32_t now)
{
    platform_status_t status = PLATFORM_NOT_READY;

    if ((light_service.sensor != 0) && (light_service.sensor->ops != 0) &&
        (light_service.sensor->ops->init != 0)) {
        status = light_service.sensor->ops->init(light_service.sensor);
    }
    light_service.last_init_ms = now;
    if (status == PLATFORM_OK) {
        light_service.sensor_ready = 1U;
        light_service.status.err = 0U;
        light_service.sensor_wait_until_ms =
            now + LIGHT_SERVICE_SENSOR_WAIT_MS;
    } else {
        light_service.sensor_ready = 0U;
        light_service.status.ok = 0U;
        light_service.status.err = 1U;
    }
}

/**
 * @brief 读取一次传感器并更新 lux/ok/alarm。
 */
static void light_service_sample(uint32_t now)
{
    platform_status_t status = PLATFORM_NOT_READY;
    uint16_t raw = 0U;
    uint32_t lux;

    if ((light_service.sensor != 0) && (light_service.sensor->ops != 0) &&
        (light_service.sensor->ops->read_raw != 0)) {
        status = light_service.sensor->ops->read_raw(light_service.sensor, &raw);
    }

    if (status == PLATFORM_OK) {
        /* lux = raw / 1.2 = raw * 5 / 6，四舍五入取整数。 */
        lux = ((uint32_t)raw * 5U + 3U) / 6U;
        if (lux > 65535U) {
            lux = 65535U;
        }
        light_service.status.raw = raw;
        light_service.status.lux = (uint16_t)lux;
        light_service.status.ok = 1U;
        light_service.status.err = 0U;
    } else {
        light_service.status.raw = 0U;
        light_service.status.lux = 0U;
        light_service.status.ok = 0U;
        light_service.status.err = 2U;
        light_service.sensor_ready = 0U;
        light_service.last_init_ms = now;
    }

    light_service_evaluate_alarm();
    light_service.last_sample_ms = now;
}

/**
 * @brief 每 60 s 自动把光照 JSON 提交给 DTU 服务（失败 5 s 后重试）。
 */
static void light_service_cloud_poll(uint32_t now)
{
    const dtu_service_status_t *dtu;
    char json[224];
    int written;
    uint32_t due;

    if ((light_service.cloud_enabled == 0U) ||
        (light_service.status.ok == 0U)) {
        return;
    }

    /* 周期到期判断；首次就绪后立即尝试一次，之后每 60 s 一次。 */
    if (light_service.last_cloud_ok_ms != 0U) {
        if ((uint32_t)(now - light_service.last_cloud_ok_ms) <
            LIGHT_SERVICE_CLOUD_PERIOD_MS) {
            return;
        }
    }

    /* 失败/忙碌时节流重试，避免主循环反复组包。 */
    if ((light_service.last_cloud_try_ms != 0U) &&
        ((uint32_t)(now - light_service.last_cloud_try_ms) <
         LIGHT_SERVICE_CLOUD_RETRY_MS)) {
        return;
    }
    light_service.last_cloud_try_ms = now;

    dtu = dtu_service_get_status();
    if ((dtu == 0) || (dtu->ready == 0U) || (dtu->imei[0] == '\0')) {
        return;
    }

    due = (dtu->netstatus == 1U) ? 1U : 0U;
    if (due == 0U) {
        return;
    }

    written = snprintf(json, sizeof(json),
                       "{\"v\":1,\"type\":\"lux\",\"dev\":\"YB2511-1\","
                       "\"imei\":\"%s\",\"lux\":%u,\"raw\":%u,"
                       "\"th\":%u,\"alarm\":%u,\"ts_ms\":%lu}",
                       dtu->imei,
                       (unsigned)light_service.status.lux,
                       (unsigned)light_service.status.raw,
                       (unsigned)light_service.status.threshold,
                       (unsigned)light_service.status.alarm,
                       (unsigned long)now);
    if ((written <= 0) || ((uint32_t)written >= sizeof(json))) {
        return;
    }

    if (dtu_service_submit_lux((const uint8_t *)json,
                               (uint32_t)written) != 0U) {
        light_service.last_cloud_ok_ms = now;
    }
}

/**
 * @brief 初始化光照服务。
 */
platform_status_t light_service_init(void)
{
    const platform_board_t *board = platform_board_get();
    uint32_t now;

    memset(&light_service, 0, sizeof(light_service));

    if (board == 0) {
        return PLATFORM_NOT_READY;
    }

    light_service.sensor = board->light_sensor;
    light_service.buzzer = board->buzzer;
    light_service.status.threshold = LIGHT_SERVICE_DEFAULT_THRESHOLD_LX;
    light_service.status.ok = 0U;
    light_service.buzzer_output = 0U;

    if ((light_service.buzzer != 0) && (light_service.buzzer->ops != 0) &&
        (light_service.buzzer->ops->init != 0)) {
        (void)light_service.buzzer->ops->init(light_service.buzzer);
    }

    now = platform_time_get_ms();
    light_service_try_sensor_init(now);
    light_service.last_sample_ms = now;
    light_service.last_report_ms = now;
    light_service_melody_start(now);
    light_service_apply_buzzer();

    return PLATFORM_OK;
}

/**
 * @brief 主循环轮询。
 */
void light_service_poll(void)
{
    uint32_t now = platform_time_get_ms();

    light_service_melody_poll(now);

    if (light_service.sensor_ready == 0U) {
        if ((uint32_t)(now - light_service.last_init_ms) >=
            LIGHT_SERVICE_SENSOR_RETRY_MS) {
            light_service_try_sensor_init(now);
        }
    } else if (((int32_t)(now - light_service.sensor_wait_until_ms) >= 0) &&
               ((uint32_t)(now - light_service.last_sample_ms) >=
                LIGHT_SERVICE_SAMPLE_PERIOD_MS)) {
        light_service_sample(now);
        light_service_apply_buzzer();
    }

    if ((uint32_t)(now - light_service.last_report_ms) >=
        LIGHT_SERVICE_REPORT_PERIOD_MS) {
        light_service.last_report_ms = now;
        printf("LUX lux=%u raw=%u th=%u alarm=%u ok=%u err=%u\r\n",
               (unsigned)light_service.status.lux,
               (unsigned)light_service.status.raw,
               (unsigned)light_service.status.threshold,
               (unsigned)light_service.status.alarm,
               (unsigned)light_service.status.ok,
               (unsigned)light_service.status.err);
    }

    light_service_cloud_poll(now);
}

/**
 * @brief 设置报警阈值。
 */
void light_service_set_threshold(uint16_t lux)
{
    if (light_service.status.threshold != lux) {
        light_service.status.threshold = lux;
        light_service_evaluate_alarm();
        light_service_apply_buzzer();
    }
}

/**
 * @brief 读取当前报警阈值。
 */
uint16_t light_service_get_threshold(void)
{
    return light_service.status.threshold;
}

/**
 * @brief 允许/禁止自动云端上报。
 */
void light_service_set_cloud_upload(uint8_t enabled)
{
    light_service.cloud_enabled = (enabled != 0U) ? 1U : 0U;
}

/**
 * @brief 处理 USART1 文本命令行。
 */
void light_service_handle_uart_line(const char *line)
{
    const char *p;
    uint32_t value = 0U;
    uint8_t any = 0U;

    if (line == 0) {
        return;
    }
    if ((line[0] != 'L') || (line[1] != 'U') || (line[2] != 'X') ||
        (line[3] != ' ')) {
        return;
    }

    p = &line[4];
    while ((*p == ' ') || (*p == '\t')) {
        p++;
    }
    if ((p[0] != 'T') || (p[1] != 'H') || (p[2] != '=')) {
        return;
    }
    p = &p[3];

    while ((*p >= '0') && (*p <= '9')) {
        value = (value * 10U) + (uint32_t)(*p - '0');
        if (value > 65535U) {
            return;
        }
        any = 1U;
        p++;
    }
    if ((any == 0U) || (*p != '\0')) {
        return;
    }

    light_service_set_threshold((uint16_t)value);
}

/**
 * @brief 获取状态快照。
 */
const light_service_status_t *light_service_get_status(void)
{
    return &light_service.status;
}
