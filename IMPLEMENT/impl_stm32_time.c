/**
 * @file impl_stm32_time.c
 * @brief 实现层：使用 TIM6 提供 1 ms 单调时基。
 *
 * 不使用 SysTick：SYSTEM/delay/delay_us/delay_xms 会直接重配 SysTick 的
 * LOAD/VAL 并开关计数器，二者不能共用。TIM6 是基础定时器，与 TIM2/TIM5
 * 不冲突，也没有引脚复用。
 */

#include "impl_stm32_time.h"
#include "stm32f4xx.h"
#include "stm32f4xx_rcc.h"
#include "stm32f4xx_tim.h"
#include "misc.h"

#define IMPL_STM32_TIME_TIMER_CLOCK_HZ  72000000U  /* APB1 定时器时钟 72 MHz */
#define IMPL_STM32_TIME_COUNTER_HZ      1000000U   /* 预分频后 1 MHz，计数 1 µs/次 */
#define IMPL_STM32_TIME_TICK_HZ         1000U      /* 1 ms 更新中断 */

static volatile uint32_t impl_stm32_time_ms;

/**
 * @brief 初始化 TIM6 为 1 ms 更新中断。
 */
void platform_time_init(void)
{
    TIM_TimeBaseInitTypeDef tim;
    NVIC_InitTypeDef nvic;

    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM6, ENABLE);

    impl_stm32_time_ms = 0U;

    TIM_TimeBaseStructInit(&tim);
    /*
     * 72 MHz / 72 = 1 MHz（1 µs/计数），再计 1000 次 = 1 ms。
     * 不能把 72 MHz 直接分到 1 kHz 又把周期设成 1000——那会变成 1 Hz。
     */
    tim.TIM_Prescaler = (uint16_t)((IMPL_STM32_TIME_TIMER_CLOCK_HZ /
                                    IMPL_STM32_TIME_COUNTER_HZ) - 1U);
    tim.TIM_Period = (IMPL_STM32_TIME_TICK_HZ - 1U);
    tim.TIM_CounterMode = TIM_CounterMode_Up;
    tim.TIM_ClockDivision = TIM_CKD_DIV1;
    tim.TIM_RepetitionCounter = 0U;
    TIM_TimeBaseInit(TIM6, &tim);

    TIM_ClearFlag(TIM6, TIM_FLAG_Update);
    TIM_ITConfig(TIM6, TIM_IT_Update, ENABLE);

    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_1);
    nvic.NVIC_IRQChannel = TIM6_DAC_IRQn;
    /*
     * Group_1 只有 1 位抢占优先级（0/1）：ADC 用 0，USB 用 1；
     * 1 ms 时基与 USB 同为抢占 1，低于 ADC，足够保持采样优先。
     */
    nvic.NVIC_IRQChannelPreemptionPriority = 1U;
    nvic.NVIC_IRQChannelSubPriority = 0U;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);

    TIM_Cmd(TIM6, ENABLE);
}

/**
 * @brief 获取上电以来的毫秒数。
 */
uint32_t platform_time_get_ms(void)
{
    return impl_stm32_time_ms;
}

/**
 * @brief 启动文件引用的 TIM6_DAC 中断入口。
 */
void TIM6_DAC_IRQHandler(void)
{
    if (TIM_GetITStatus(TIM6, TIM_IT_Update) != RESET) {
        TIM_ClearITPendingBit(TIM6, TIM_IT_Update);
        impl_stm32_time_ms++;
    }
}
