/**
 * @file vendor_stm32_stepper.c
 * @brief STM32F407 脉冲型步进电机驱动：PD12(TIM4_CH1) 输出 PUL，PD11 输出 DIR。
 *
 * 分层位置：SERVICE -> PLATFORM -> IMPLEMENT -> VENDOR(本文件)。
 *
 * 硬件连接（电机接口 2 / RJ1）：
 *   - RJ1 pin4 (PD12) -> TL60-P PUL+；
 *   - RJ1 pin3 (PD11) -> TL60-P DIR+；
 *   - PUL-/DIR- 回板 GND（共地）；
 *   - ENA 悬空（TL60-P 手册允许）。
 *
 * 实现要点：
 *   1. TIM4 工作在 72 MHz，预分频 71 得到 1 MHz 计数时钟；
 *   2. CH1 用 PWM1 模式输出 50% 占空脉冲，一个 PWM 周期 = 一个步进脉冲；
 *   3. TIM4 更新中断里逐脉冲计数，并按“整数梯形加减速”调整下一周期 ARR；
 *   4. 短行程自动降峰值频率（三角速度曲线），避免末端频率过高丢步；
 *   5. 完成/停止时把 CH1 强制为无效电平（PUL 低），避免光耦长期导通。
 *
 * 注意：ARR/CCR 预装载已关闭，更新中断里写入的 ARR/CCR 对当前周期立即生效；
 * 写入时机固定在更新事件之后（计数器刚回 0），不会产生半周期毛刺。
 */

#include "vendor_stm32_stepper.h"

#include <stdint.h>

#include "stm32f4xx.h"
#include "sys.h"

/* ---------------- 硬件映射 ---------------- */
#define VENDOR_STEPPER_DIR_PORT             GPIOD
#define VENDOR_STEPPER_DIR_PIN              GPIO_Pin_11
#define VENDOR_STEPPER_PUL_PORT             GPIOD
#define VENDOR_STEPPER_PUL_PIN              GPIO_Pin_12
#define VENDOR_STEPPER_PUL_PIN_SOURCE       GPIO_PinSource12
#define VENDOR_STEPPER_PUL_AF               GPIO_AF_TIM4
#define VENDOR_STEPPER_TIM                     TIM4
#define VENDOR_STEPPER_TIM_CLK               RCC_APB1Periph_TIM4

/* ---------------- 时钟与频率约束 ---------------- */
#define VENDOR_STEPPER_TIMER_INPUT_HZ       72000000U   /* APB1 定时器时钟 72 MHz */
#define VENDOR_STEPPER_TIMER_TICK_HZ        1000000U    /* 预分频后 1 MHz */
#define VENDOR_STEPPER_PRESCALER            (VENDOR_STEPPER_TIMER_INPUT_HZ / \
                                             VENDOR_STEPPER_TIMER_TICK_HZ - 1U)
#define VENDOR_STEPPER_MIN_FREQ_HZ          100U        /* 最低脉冲频率 */
#define VENDOR_STEPPER_MAX_FREQ_HZ          20000U      /* 最高脉冲频率（Z 轴用不到 20k） */
#define VENDOR_STEPPER_START_FREQ_HZ        500U        /* 起步/停止频率 */
#define VENDOR_STEPPER_MIN_ACCEL_HZ_S       100U
#define VENDOR_STEPPER_MAX_ACCEL_HZ_S       200000U

/* 若现场发现 DIR 逻辑相反，把该宏改为 1（或交换 DIR+/DIR- 接线）。 */
#define VENDOR_STEPPER_DIR_INVERT           0

/* ---------------- 运行状态 ---------------- */
static volatile platform_stepper_state_t vendor_stepper_state = PLATFORM_STEPPER_IDLE;
static volatile int32_t vendor_stepper_position;
static volatile int32_t vendor_stepper_remaining;
static volatile uint32_t vendor_stepper_freq_hz;
static volatile uint32_t vendor_stepper_target_freq_hz;
static volatile uint32_t vendor_stepper_min_freq_hz;
static volatile uint32_t vendor_stepper_accel_hz_s;
static volatile int8_t vendor_stepper_dir = 1;
static volatile uint32_t vendor_stepper_error;
static uint8_t vendor_stepper_initialized;

/**
 * @brief DIR 建立延时：TL60-P 要求方向信号先于脉冲至少 5 µs。
 *
 * 144 MHz 下循环 1200 次约为几十微秒，远大于 5 µs，保证可靠换向。
 */
static void vendor_stepper_dir_setup_delay(void)
{
    volatile uint32_t i;

    for (i = 0U; i < 1200U; i++) {
        (void)i;
    }
}

/**
 * @brief 64 位整数平方根（用于计算短行程的三角速度峰值）。
 *
 * @param value 待开方值。
 * @return 向下取整的平方根。
 */
static uint32_t vendor_stepper_isqrt64(uint64_t value)
{
    uint64_t remain = value;
    uint64_t root = 0U;
    uint64_t bit = (uint64_t)1U << 62;

    while (bit > remain) {
        bit >>= 2;
    }
    while (bit != 0U) {
        if (remain >= root + bit) {
            remain -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)root;
}

/**
 * @brief 按目标 ARR 配置 TIM4 CH1 为 PWM1、50% 占空。
 *
 * @param arr 周期寄存器值（1 MHz 计数下 ARR = 1000000 / 频率 - 1）。
 */
static void vendor_stepper_pwm_apply(uint32_t arr)
{
    TIM_OCInitTypeDef oc;

    if (arr < 2U) {
        arr = 2U;
    }

    TIM_OCStructInit(&oc);
    oc.TIM_OCMode = TIM_OCMode_PWM1;
    oc.TIM_OutputState = TIM_OutputState_Enable;
    oc.TIM_Pulse = (arr + 1U) / 2U;
    oc.TIM_OCPolarity = TIM_OCPolarity_High;
    TIM_OC1Init(VENDOR_STEPPER_TIM, &oc);

    /* 关闭预装载：更新中断里修改 ARR/CCR 立即生效，避免下一周期仍用旧值。 */
    TIM_OC1PreloadConfig(VENDOR_STEPPER_TIM, TIM_OCPreload_Disable);
    VENDOR_STEPPER_TIM->ARR = arr;
    VENDOR_STEPPER_TIM->CCR1 = (arr + 1U) / 2U;
}

/**
 * @brief GPIO 初始化：PD11 推挽输出（DIR），PD12 复用 TIM4_CH1（PUL）。
 */
static void vendor_stepper_gpio_init(void)
{
    GPIO_InitTypeDef gpio;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOD, ENABLE);

    /* DIR 先输出低电平，保证上电/初始化时方向确定。 */
    GPIO_ResetBits(VENDOR_STEPPER_DIR_PORT, VENDOR_STEPPER_DIR_PIN);
    gpio.GPIO_Pin = VENDOR_STEPPER_DIR_PIN;
    gpio.GPIO_Mode = GPIO_Mode_OUT;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_PuPd = GPIO_PuPd_NOPULL;
    GPIO_Init(VENDOR_STEPPER_DIR_PORT, &gpio);

    /* PUL：PD12 复用为 TIM4_CH1。 */
    GPIO_PinAFConfig(VENDOR_STEPPER_PUL_PORT, VENDOR_STEPPER_PUL_PIN_SOURCE,
                     VENDOR_STEPPER_PUL_AF);
    gpio.GPIO_Pin = VENDOR_STEPPER_PUL_PIN;
    gpio.GPIO_Mode = GPIO_Mode_AF;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_PuPd = GPIO_PuPd_NOPULL;
    GPIO_Init(VENDOR_STEPPER_PUL_PORT, &gpio);
}

/**
 * @brief TIM4 初始化：1 MHz 计数、PWM1、更新中断、NVIC。
 *
 * 更新中断优先级放在抢占 0、子优先级 5：
 *   - 与 DMA2_Stream0（抢占 0）同级，不会打断 ADC 采样主通路；
 *   - 高于 USB OTG（抢占 1），避免 USB 长中断把脉冲停止推迟太多。
 */
static void vendor_stepper_timer_init(void)
{
    TIM_TimeBaseInitTypeDef time_base;
    NVIC_InitTypeDef nvic;

    RCC_APB1PeriphClockCmd(VENDOR_STEPPER_TIM_CLK, ENABLE);

    TIM_TimeBaseStructInit(&time_base);
    time_base.TIM_Prescaler = VENDOR_STEPPER_PRESCALER;
    time_base.TIM_CounterMode = TIM_CounterMode_Up;
    time_base.TIM_Period = 999U;
    time_base.TIM_ClockDivision = TIM_CKD_DIV1;
    time_base.TIM_RepetitionCounter = 0U;
    TIM_TimeBaseInit(VENDOR_STEPPER_TIM, &time_base);
    TIM_ARRPreloadConfig(VENDOR_STEPPER_TIM, DISABLE);

    vendor_stepper_pwm_apply(999U);
    /* 初始化后先强制 PUL 低，避免定时器未启动时 PWM1 逻辑把引脚拉高。 */
    TIM_ForcedOC1Config(VENDOR_STEPPER_TIM, TIM_ForcedAction_InActive);
    TIM_Cmd(VENDOR_STEPPER_TIM, DISABLE);
    TIM_ITConfig(VENDOR_STEPPER_TIM, TIM_IT_Update, DISABLE);
    TIM_ClearITPendingBit(VENDOR_STEPPER_TIM, TIM_IT_Update);

    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_1);
    nvic.NVIC_IRQChannel = TIM4_IRQn;
    nvic.NVIC_IRQChannelPreemptionPriority = 0U;
    nvic.NVIC_IRQChannelSubPriority = 5U;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);
}

/**
 * @brief 初始化步进电机（重复调用安全）。
 */
static platform_status_t vendor_stepper_init(platform_stepper_t *stepper)
{
    (void)stepper;

    if (vendor_stepper_initialized != 0U) {
        return PLATFORM_OK;
    }

    vendor_stepper_gpio_init();
    vendor_stepper_timer_init();

    vendor_stepper_state = PLATFORM_STEPPER_IDLE;
    vendor_stepper_position = 0;
    vendor_stepper_remaining = 0;
    vendor_stepper_freq_hz = 0U;
    vendor_stepper_error = 0U;
    vendor_stepper_initialized = 1U;

    return PLATFORM_OK;
}

/**
 * @brief 执行一次相对脉冲运动。
 *
 * @param pulses 有符号脉冲数（正方向由 DIR 电平决定）。
 * @param freq_hz 目标脉冲频率，100~20000 Hz。
 * @param accel_hz_s 加减速度，100~200000 Hz/s。
 * @return PLATFORM_OK / PLATFORM_BUSY / PLATFORM_INVALID_PARAM。
 */
static platform_status_t vendor_stepper_move(platform_stepper_t *stepper,
                                             int32_t pulses,
                                             uint32_t freq_hz,
                                             uint32_t accel_hz_s)
{
    uint32_t count;
    uint32_t start_freq;
    uint32_t peak_freq;
    uint32_t arr;
    uint8_t dir_level;

    (void)stepper;

    if ((pulses == 0) || (pulses == (-2147483647 - 1))) {
        return PLATFORM_INVALID_PARAM;
    }
    if ((freq_hz < VENDOR_STEPPER_MIN_FREQ_HZ) ||
        (freq_hz > VENDOR_STEPPER_MAX_FREQ_HZ)) {
        return PLATFORM_INVALID_PARAM;
    }
    if ((accel_hz_s < VENDOR_STEPPER_MIN_ACCEL_HZ_S) ||
        (accel_hz_s > VENDOR_STEPPER_MAX_ACCEL_HZ_S)) {
        return PLATFORM_INVALID_PARAM;
    }

    INTX_DISABLE();
    if (vendor_stepper_state == PLATFORM_STEPPER_MOVING) {
        INTX_ENABLE();
        return PLATFORM_BUSY;
    }
    INTX_ENABLE();

    count = (uint32_t)((pulses > 0) ? pulses : -pulses);
    start_freq = (freq_hz < VENDOR_STEPPER_START_FREQ_HZ)
                     ? freq_hz : VENDOR_STEPPER_START_FREQ_HZ;

    /*
     * 三角/梯形速度曲线：短行程时峰值频率受限于
     *   f_peak = sqrt(accel × 总脉冲数)，
     * 保证加速段 + 减速段脉冲数不超过总行程，末端不会高速急停丢步。
     */
    peak_freq = vendor_stepper_isqrt64((uint64_t)accel_hz_s * count);
    if (peak_freq > freq_hz) {
        peak_freq = freq_hz;
    }
    if (peak_freq < start_freq) {
        peak_freq = start_freq;
    }

    /* 方向：DIR 先建立，再启动脉冲。 */
    dir_level = (uint8_t)((pulses > 0) ? 1U : 0U);
#if VENDOR_STEPPER_DIR_INVERT
    dir_level = (uint8_t)(dir_level != 0U ? 0U : 1U);
#endif
    if (dir_level != 0U) {
        GPIO_SetBits(VENDOR_STEPPER_DIR_PORT, VENDOR_STEPPER_DIR_PIN);
    } else {
        GPIO_ResetBits(VENDOR_STEPPER_DIR_PORT, VENDOR_STEPPER_DIR_PIN);
    }
    vendor_stepper_dir_setup_delay();

    arr = (VENDOR_STEPPER_TIMER_TICK_HZ / start_freq) - 1U;
    if (arr < 2U) {
        arr = 2U;
    }

    INTX_DISABLE();
    vendor_stepper_dir = (int8_t)((pulses > 0) ? 1 : -1);
    vendor_stepper_target_freq_hz = peak_freq;
    vendor_stepper_min_freq_hz = start_freq;
    vendor_stepper_accel_hz_s = accel_hz_s;
    vendor_stepper_freq_hz = start_freq;
    vendor_stepper_remaining = (int32_t)count;
    vendor_stepper_error = 0U;
    vendor_stepper_state = PLATFORM_STEPPER_MOVING;

    vendor_stepper_pwm_apply(arr);
    TIM_SetCounter(VENDOR_STEPPER_TIM, 0U);
    TIM_ClearITPendingBit(VENDOR_STEPPER_TIM, TIM_IT_Update);
    TIM_ITConfig(VENDOR_STEPPER_TIM, TIM_IT_Update, ENABLE);
    TIM_Cmd(VENDOR_STEPPER_TIM, ENABLE);
    INTX_ENABLE();

    return PLATFORM_OK;
}

/**
 * @brief 立即停止脉冲输出（保留累计位置）。
 */
static platform_status_t vendor_stepper_stop(platform_stepper_t *stepper)
{
    (void)stepper;

    TIM_ITConfig(VENDOR_STEPPER_TIM, TIM_IT_Update, DISABLE);
    TIM_ForcedOC1Config(VENDOR_STEPPER_TIM, TIM_ForcedAction_InActive);
    TIM_Cmd(VENDOR_STEPPER_TIM, DISABLE);

    INTX_DISABLE();
    vendor_stepper_state = PLATFORM_STEPPER_IDLE;
    vendor_stepper_remaining = 0;
    vendor_stepper_freq_hz = 0U;
    INTX_ENABLE();

    return PLATFORM_OK;
}

/**
 * @brief 读取状态快照（临界区内拷贝，避免与 TIM4 中断竞争）。
 */
static void vendor_stepper_get_status(platform_stepper_t *stepper,
                                      platform_stepper_status_t *status)
{
    (void)stepper;

    if (status == 0) {
        return;
    }

    INTX_DISABLE();
    status->state = vendor_stepper_state;
    status->position = vendor_stepper_position;
    status->remaining = vendor_stepper_remaining;
    status->freq_hz = vendor_stepper_freq_hz;
    status->error = vendor_stepper_error;
    INTX_ENABLE();
}

/**
 * @brief 设置累计位置（不产生运动）。
 */
static void vendor_stepper_set_position(platform_stepper_t *stepper,
                                        int32_t position)
{
    (void)stepper;

    INTX_DISABLE();
    vendor_stepper_position = position;
    INTX_ENABLE();
}

/**
 * @brief TIM4 更新中断：每个 PWM 周期结束计一个脉冲，并计算下一周期频率。
 *
 * 速度曲线（整数梯形/三角）：
 *   - 剩余脉冲 > 当前速度的减速距离时，按 accel 加速到峰值频率；
 *   - 剩余脉冲 <= 减速距离时，按 accel 减速到起步频率；
 *   - 频率限制在 [min_freq, target_freq]。
 */
void TIM4_IRQHandler(void)
{
    uint32_t freq;
    uint32_t dt_us;
    uint32_t df;
    uint32_t decel_pulses;
    uint32_t arr;

    if (TIM_GetITStatus(VENDOR_STEPPER_TIM, TIM_IT_Update) == RESET) {
        return;
    }
    TIM_ClearITPendingBit(VENDOR_STEPPER_TIM, TIM_IT_Update);

    if (vendor_stepper_state != PLATFORM_STEPPER_MOVING) {
        return;
    }

    vendor_stepper_position += vendor_stepper_dir;
    vendor_stepper_remaining--;

    if (vendor_stepper_remaining <= 0) {
        vendor_stepper_remaining = 0;
        vendor_stepper_freq_hz = 0U;
        vendor_stepper_state = PLATFORM_STEPPER_DONE;
        TIM_ITConfig(VENDOR_STEPPER_TIM, TIM_IT_Update, DISABLE);
        TIM_ForcedOC1Config(VENDOR_STEPPER_TIM, TIM_ForcedAction_InActive);
        TIM_Cmd(VENDOR_STEPPER_TIM, DISABLE);
        return;
    }

    freq = vendor_stepper_freq_hz;
    if (freq == 0U) {
        freq = vendor_stepper_min_freq_hz;
    }

    /* 一个脉冲周期的微秒数。 */
    dt_us = VENDOR_STEPPER_TIMER_TICK_HZ / freq;
    if (dt_us == 0U) {
        dt_us = 1U;
    }
    /* 本周期应改变多少 Hz：accel × dt。 */
    df = (uint32_t)(((uint64_t)vendor_stepper_accel_hz_s * dt_us) /
                    VENDOR_STEPPER_TIMER_TICK_HZ);
    if (df == 0U) {
        df = 1U;
    }

    /* 当前速度下的减速距离：f² / (2a)。 */
    decel_pulses = (uint32_t)(((uint64_t)freq * freq) /
                              (2ULL * vendor_stepper_accel_hz_s));

    if ((uint32_t)vendor_stepper_remaining <= decel_pulses) {
        if (freq > vendor_stepper_min_freq_hz) {
            freq = (freq > df) ? (freq - df) : vendor_stepper_min_freq_hz;
        }
    } else if (freq < vendor_stepper_target_freq_hz) {
        freq += df;
        if (freq > vendor_stepper_target_freq_hz) {
            freq = vendor_stepper_target_freq_hz;
        }
    }

    if (freq < VENDOR_STEPPER_MIN_FREQ_HZ) {
        freq = VENDOR_STEPPER_MIN_FREQ_HZ;
    }
    if (freq > VENDOR_STEPPER_MAX_FREQ_HZ) {
        freq = VENDOR_STEPPER_MAX_FREQ_HZ;
    }

    vendor_stepper_freq_hz = freq;
    arr = (VENDOR_STEPPER_TIMER_TICK_HZ / freq) - 1U;
    if (arr < 2U) {
        arr = 2U;
    }
    /* 更新事件之后计数器刚回 0，此时改 ARR/CCR 对当前周期立即生效。 */
    VENDOR_STEPPER_TIM->ARR = arr;
    VENDOR_STEPPER_TIM->CCR1 = (arr + 1U) / 2U;
}

/**
 * @brief 步进电机操作表。
 */
static const platform_stepper_ops_t vendor_stepper_ops = {
    vendor_stepper_init,
    vendor_stepper_move,
    vendor_stepper_stop,
    vendor_stepper_get_status,
    vendor_stepper_set_position
};

static platform_stepper_t vendor_stepper = {
    &vendor_stepper_ops,
    0
};

/**
 * @brief 获取步进电机 platform 对象。
 */
platform_stepper_t *vendor_stm32_stepper_get(void)
{
    return &vendor_stepper;
}
