/**
 * @file platform_stepper.h
 * @brief 步进电机（PUL/DIR 脉冲型）平台抽象接口。
 *
 * 分层位置：SERVICE -> PLATFORM(本文件) -> IMPLEMENT -> VENDOR。
 *
 * 当前只抽象“相对脉冲运动”所需的最小接口：
 *   - init：初始化 PUL/DIR 引脚与脉冲定时器；
 *   - move：按有符号脉冲数、目标频率和加速度做一次相对运动；
 *   - stop：立即停止脉冲输出（保留当前位置）；
 *   - get_status：读取当前状态、累计位置、剩余脉冲、当前频率；
 *   - set_position：软件清零/设置累计位置（不产生运动）。
 *
 * 说明：本层不出现任何 STM32 寄存器或引脚编号，具体引脚由 VENDOR 层决定。
 */

#ifndef PLATFORM_STEPPER_H
#define PLATFORM_STEPPER_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief 步进电机对象前向声明。
 */
typedef struct platform_stepper platform_stepper_t;

/**
 * @brief 步进电机运行状态。
 */
typedef enum {
    PLATFORM_STEPPER_IDLE = 0,     /**< 空闲（未运动或已停止） */
    PLATFORM_STEPPER_MOVING = 1,   /**< 正在输出脉冲 */
    PLATFORM_STEPPER_DONE = 2,     /**< 上一次相对运动已完成 */
    PLATFORM_STEPPER_ERROR = 3     /**< 驱动器/参数错误 */
} platform_stepper_state_t;

/**
 * @brief 步进电机状态快照。
 *
 * @param state 当前状态。
 * @param position 累计脉冲位置（有符号，正方向由 VENDOR 层定义）。
 * @param remaining 本次运动剩余脉冲（DONE/IDLE 时为 0）。
 * @param freq_hz 当前脉冲频率（IDLE/DONE 时为 0）。
 * @param error 错误码，0 表示无错误。
 */
typedef struct {
    platform_stepper_state_t state;
    int32_t position;
    int32_t remaining;
    uint32_t freq_hz;
    uint32_t error;
} platform_stepper_status_t;

/**
 * @brief 步进电机操作表。
 */
typedef struct {
    platform_status_t (*init)(platform_stepper_t *stepper);
    platform_status_t (*move)(platform_stepper_t *stepper,
                              int32_t pulses,
                              uint32_t freq_hz,
                              uint32_t accel_hz_s);
    platform_status_t (*stop)(platform_stepper_t *stepper);
    void (*get_status)(platform_stepper_t *stepper,
                       platform_stepper_status_t *status);
    void (*set_position)(platform_stepper_t *stepper, int32_t position);
} platform_stepper_ops_t;

/**
 * @brief 步进电机平台对象。
 *
 * @param ops 实现层提供的操作表。
 * @param impl 实现层私有对象，platform/service 不解析其具体类型。
 */
struct platform_stepper {
    const platform_stepper_ops_t *ops;
    void *impl;
};

#endif /* PLATFORM_STEPPER_H */
