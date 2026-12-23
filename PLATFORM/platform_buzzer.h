/**
 * @file platform_buzzer.h
 * @brief 蜂鸣器抽象接口（低电平触发有源蜂鸣器，纯头文件）。
 *
 * 只暴露两个动作：
 *   - init：初始化控制引脚，默认关闭；
 *   - set：on 非 0 表示鸣响，0 表示静音。
 *
 * 启动旋律与阈值报警的时序由 SERVICE 层 light_service 负责。
 */

#ifndef PLATFORM_BUZZER_H
#define PLATFORM_BUZZER_H

#include <stdint.h>

#include "platform_status.h"

/**
 * @brief 蜂鸣器对象前向声明。
 */
typedef struct platform_buzzer platform_buzzer_t;

/**
 * @brief 蜂鸣器操作表。
 *
 * @param init 初始化控制引脚（默认静音）。
 * @param set 控制鸣响/静音；低电平触发模块内部自动取反。
 */
typedef struct {
    platform_status_t (*init)(platform_buzzer_t *buzzer);
    void (*set)(platform_buzzer_t *buzzer, uint8_t on);
} platform_buzzer_ops_t;

/**
 * @brief 蜂鸣器平台对象。
 */
struct platform_buzzer {
    const platform_buzzer_ops_t *ops;
    void *impl;
};

#endif
