/**
 * @file vendor_stm32_buzzer.c
 * @brief 驱动层：STM32F407 PB0 低电平触发有源蜂鸣器。
 *
 * 低电平触发模块（VCC/GND/I/O）内部通常为 PNP 三极管高边开关：
 *   - PB0 输出低电平 -> 蜂鸣器响；
 *   - PB0 输出高电平 -> 蜂鸣器静音。
 *
 * 注意：初始化时先把 ODR 置高，再把引脚配置为推挽输出，避免上电瞬间
 * 输出低电平导致蜂鸣器响一声。
 */

#include "vendor_stm32_buzzer.h"

#include "stm32f4xx.h"
#include "stm32f4xx_gpio.h"
#include "stm32f4xx_rcc.h"

#define VENDOR_BUZZER_PORT          GPIOB
#define VENDOR_BUZZER_PIN           GPIO_Pin_0

/**
 * @brief 初始化 PB0 为推挽输出并默认静音。
 */
platform_status_t vendor_stm32_buzzer_init(void)
{
    GPIO_InitTypeDef gpio;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOB, ENABLE);

    /* 先置高电平，再切换为输出，保证上电默认为静音。 */
    GPIO_SetBits(VENDOR_BUZZER_PORT, VENDOR_BUZZER_PIN);

    gpio.GPIO_Pin = VENDOR_BUZZER_PIN;
    gpio.GPIO_Mode = GPIO_Mode_OUT;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    gpio.GPIO_PuPd = GPIO_PuPd_UP;
    GPIO_Init(VENDOR_BUZZER_PORT, &gpio);

    return PLATFORM_OK;
}

/**
 * @brief 控制蜂鸣器鸣响或静音（低电平触发）。
 */
void vendor_stm32_buzzer_set(uint8_t on)
{
    if (on != 0U) {
        GPIO_ResetBits(VENDOR_BUZZER_PORT, VENDOR_BUZZER_PIN);
    } else {
        GPIO_SetBits(VENDOR_BUZZER_PORT, VENDOR_BUZZER_PIN);
    }
}
