/**
 * @file light_service.h
 * @brief 服务层：BH1750 光照采样、阈值报警、启动音乐与自动云端上报。
 *
 * 职责：
 *   - 每 500 ms 读取一次 BH1750 原始值并换算整数 lx（raw / 1.2）；
 *   - 每 1 s 经 USART1 输出一行：
 *       LUX lux=<u16> raw=<u16> th=<u16> alarm=<0/1> ok=<0/1>
 *   - 解析上位机文本命令 LUX TH=<0~65535>（0 表示关闭报警）；
 *   - 上电播放一段节奏型启动音乐（低电平触发有源蜂鸣器）；
 *   - 启动音乐结束后，若 lux 超过阈值则蜂鸣器持续鸣响，低于阈值则静音；
 *   - 每 60 s 把最新光照 JSON 提交给 dtu_service，经 M100MG-C1 上报云服务器。
 */

#ifndef LIGHT_SERVICE_H
#define LIGHT_SERVICE_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief 光照服务状态快照。
 *
 * @param lux 换算后的整数光照值（lx）。
 * @param raw BH1750 原始 16 位值。
 * @param threshold 当前报警阈值（lx，0 表示关闭）。
 * @param alarm 当前报警状态（1=超过阈值）。
 * @param ok 传感器最近一次读取是否成功（1=正常，0=异常）。
 * @param err 最近错误码：0 无 / 1 初始化失败（I2C 无应答）/ 2 读取失败。
 */
typedef struct {
    uint16_t lux;
    uint16_t raw;
    uint16_t threshold;
    uint8_t alarm;
    uint8_t ok;
    uint8_t err;
} light_service_status_t;

/**
 * @brief 初始化光照服务（蜂鸣器、BH1750 与启动音乐）。
 *
 * 必须在 platform_time_init()、调试串口和 board 初始化之后调用。
 *
 * @return PLATFORM_OK 表示蜂鸣器/传感器对象可用。
 */
platform_status_t light_service_init(void);

/**
 * @brief 主循环轮询：采样、阈值报警、启动音乐、1 Hz 输出与云端上报。
 */
void light_service_poll(void);

/**
 * @brief 设置报警阈值（单位 lx，0 表示关闭报警）。
 *
 * @param lux 阈值，内部限制在 0~65535。
 */
void light_service_set_threshold(uint16_t lux);

/**
 * @brief 读取当前报警阈值。
 */
uint16_t light_service_get_threshold(void);

/**
 * @brief 允许/禁止每 60 s 自动云端上报（4G 开启时由 APP 层允许）。
 *
 * @param enabled 非 0：允许自动上报；0：关闭。
 */
void light_service_set_cloud_upload(uint8_t enabled);

/**
 * @brief 处理 USART1 收到的一行 ASCII 命令（由 link_service 调用）。
 *
 * 当前支持：LUX TH=<数字>。其他内容忽略。
 *
 * @param line 以 '\0' 结尾的命令行（不含 CR/LF）。
 */
void light_service_handle_uart_line(const char *line);

/**
 * @brief 获取最近一次光照/报警状态快照。
 */
const light_service_status_t *light_service_get_status(void);

#endif
