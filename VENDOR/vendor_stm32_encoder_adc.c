/**
 * @file vendor_stm32_encoder_adc.c
 * @brief 驱动层：编码器触发 ADC 采样、DMA 搬运与 Z 相测速（STM32F4 标准库）。
 *
 * 硬件通路：
 *   PA5(TIM2_CH1) 上升沿 -> TIM2 输入捕获 -> TRGO -> ADC1_IN2(PA2) -> DMA2_Stream0
 *   -> 半满/满中断 -> vendor_adc_emit_* -> IMPLEMENT 回调 -> SERVICE 队列；
 *   PB12 Z 相下降沿 -> EXTI12 -> 用 TIM5(1 MHz) 时间差计算 rpm。
 *
 * 关键设计：
 *   - TIM2 只负责触发：PA5 上升沿经输入捕获产生 TRGO，不产生 CPU 中断；
 *   - TIM3 经 ITR1 对同一 TRGO 计数，独立核验硬件触发数与 DMA 完成量；
 *   - DMA 工作在循环模式，半满/满中断各提交半圈（512 个）采样；
 *   - vendor_adc_dma_emit_position 记录“已经提交给上层”的位置，
 *     正常中断和 stop 冲刷共用该游标，保证停止时不漏数据、不重复提交。
 *
 * 本文件直接操作寄存器/标准库外设，不依赖 PLATFORM/SERVICE。
 */

#include "vendor_stm32_encoder_adc.h"
#include "stm32f4xx.h"
/* sys.h 提供 INTX_DISABLE/INTX_ENABLE 宏；armclang 没有 __disable_irq() 内建函数。 */
#include "sys.h"

/* 新板卡引脚分配：PA5 为 TIM2_CH1 单边沿输入，PA4 为 A 相电平输入。 */
#define VENDOR_ADC_GPIO_PORT               GPIOA
#define VENDOR_ADC_PHASE_A_PIN             GPIO_Pin_4
#define VENDOR_ADC_PHASE_B_PIN             GPIO_Pin_5
#define VENDOR_ADC_ANALOG_PIN              GPIO_Pin_2
#define VENDOR_ADC_CHANNEL                 ADC_Channel_2
/*
 * ADC 采样时间：56 个采样周期 + 8 个转换周期 = 64 周期 @36 MHz = 1.78 µs，
 * 单次转换上限约 562.5 kSa/s。4000 点/转时对应最高转速约 8437 rpm（理论）。
 * 实际建议 ≤7500~8000 rpm：8437 rpm 时编码器周期正好等于转换时间，没有余量；
 * 8000 rpm 约 533.3 kSa/s（余量约 5%），7500 rpm 约 500 kSa/s（余量约 12.5%）。
 * 若需要更长采样孔径/更低噪声，可改 112 周期（约 4500 rpm）或 144 周期（约 3552 rpm）。
 */
#define VENDOR_ADC_SAMPLE_TIME             ADC_SampleTime_28Cycles
/* 默认每个 PA5 上升沿产生 1 次 ADC 触发。 */
#define VENDOR_ADC_DEFAULT_TRIGGER_COUNTS  1U
#define VENDOR_ADC_DEFAULT_SPEED_MS        500U    /* 转速上报/停转超时周期：500 ms */
#define VENDOR_ADC_DEFAULT_COUNTS_PER_REV  4000U   /* 编码器每转计数（当前不参与 RPM 计算） */
/* ADC DMA 环形缓冲区大小，一半大小对应一次半满/满中断搬运量。 */
#define VENDOR_ADC_DMA_BUFFER_SIZE         1024U
#define VENDOR_ADC_DMA_HALF_SIZE           (VENDOR_ADC_DMA_BUFFER_SIZE / 2U)
#define VENDOR_ADC_DMA_IRQ_PREEMPT_PRIORITY 1U
#define VENDOR_ADC_DMA_IRQ_SUB_PRIORITY     0U
/* TIM5 作为 1 MHz 自由运行计数器，为每转一次的 Z 相边沿打时间戳。 */
#define VENDOR_TIM5_INPUT_CLOCK_HZ         72000000U
#define VENDOR_TIM5_TICK_HZ                1000000U
#define VENDOR_TIM5_PRESCALER              (VENDOR_TIM5_INPUT_CLOCK_HZ / VENDOR_TIM5_TICK_HZ)
#define VENDOR_Z_MAX_VALID_RPM             12000U    /* 转速上限，超过按无效处理 */
#define VENDOR_Z_MIN_PERIOD_TICKS          ((60U * VENDOR_TIM5_TICK_HZ) / VENDOR_Z_MAX_VALID_RPM) /* 12000 rpm 对应的最小周期 */
/* [NEW] ADC 从 ADON=0 重新使能后的稳定时间（F4 手册 tSTAB 约 3 us）。 */
#define VENDOR_ADC_STAB_TIME_US            3U
/* [NEW] 背压暂停后等待 Z 沿对齐恢复的超时；无 Z 脉冲（停转/传感器故障）时兜底恢复。 */
#define VENDOR_Z_RESUME_TIMEOUT_US         500000U

static vendor_stm32_encoder_adc_sample_handler_t vendor_adc_sample_handler;
static void *vendor_adc_sample_context;
static uint16_t vendor_adc_trigger_counts = VENDOR_ADC_DEFAULT_TRIGGER_COUNTS;
static uint16_t vendor_adc_speed_update_ms = VENDOR_ADC_DEFAULT_SPEED_MS;
/* [NEW] 每转完整 4000 点的期望值，仅用于 Z 相每转样本数/缺口统计。 */
static uint32_t vendor_adc_counts_per_rev = VENDOR_ADC_DEFAULT_COUNTS_PER_REV;
static uint16_t vendor_adc_dma_buffer[VENDOR_ADC_DMA_BUFFER_SIZE];
static uint8_t vendor_adc_packed_samples[VENDOR_ADC_DMA_HALF_SIZE];
static volatile uint8_t vendor_adc_acquisition_active;
/*
 * 第一个尚未提交给 service 层的 DMA 采样下标。
 * NDTR（DMA 剩余计数）只能告诉我们 DMA 当前写到了哪里；
 * 这个游标才记录了“未上送尾部”真正从哪里开始。
 */
static volatile uint32_t vendor_adc_dma_emit_position;
static volatile uint32_t vendor_adc_latest_rpm;
static volatile uint8_t vendor_adc_speed_updated;
static volatile uint32_t vendor_adc_z_last_tick;
static volatile uint32_t vendor_adc_z_last_report_tick;
static volatile uint32_t vendor_adc_speed_timeout_ticks;
static volatile uint8_t vendor_adc_z_reference_valid;
static volatile uint32_t vendor_adc_debug_dma_half_irq_count;
static volatile uint32_t vendor_adc_debug_dma_full_irq_count;
static volatile uint32_t vendor_adc_debug_samples_emitted;
static volatile uint32_t vendor_adc_debug_z_irq_count;
static volatile uint32_t vendor_adc_debug_last_z_period_us;
static volatile uint32_t vendor_adc_debug_dma_transfer_error_count;
static volatile uint32_t vendor_adc_debug_dma_direct_error_count;
static volatile uint32_t vendor_adc_debug_dma_fifo_error_count;
static volatile uint8_t vendor_adc_debug_min;
static volatile uint8_t vendor_adc_debug_max;
static volatile uint8_t vendor_adc_debug_last;
static volatile uint8_t vendor_adc_debug_sample_seen;
/*
 * [NEW] Z 相对齐与缺口统计：
 *   z_count_valid/z_last_total  以 Z 沿为基准记录累计 TIM2_TRGO 触发数（相邻 Z 沿之差 = 该转样本数）；
 *   debug_rev_samples           最近一个有效 Z 周期的样本数（正常应为每转点数，如 4000）；
 *   debug_bad_rev_count         样本数 != 每转点数的转数（暂停、漏触发、多触发都会累计）；
 *   debug_gap_samples           累计少于预期（丢失）的样本数；
 *   debug_extra_samples         累计多于预期（多触发）的样本数。
 */
static volatile uint32_t vendor_adc_z_last_total;
static uint32_t vendor_adc_z_last_completed;
static volatile uint32_t vendor_adc_first_z_sample;
static volatile uint32_t vendor_adc_valid_z_count;
static volatile uint8_t vendor_adc_z_count_valid;
static volatile uint32_t vendor_adc_debug_rev_samples;
static volatile uint32_t vendor_adc_debug_bad_rev_count;
static volatile uint32_t vendor_adc_debug_gap_samples;
static volatile uint32_t vendor_adc_debug_extra_samples;
static vendor_adc_rev_log_t vendor_adc_rev_log;

const vendor_adc_rev_log_t *vendor_adc_stopped_rev_log(void)
{
    return &vendor_adc_rev_log;
}
/* [NEW] 背压暂停后等待下一个有效 Z 沿再恢复 ADC，实现 Z 对齐恢复。 */
static volatile uint8_t vendor_adc_z_resume_pending;
static volatile uint32_t vendor_adc_z_pause_tick;

/**
 * @brief 清零所有调试计数器。
 *
 * 每次新的采集开始时调用，保证 USART 遥测里的计数只反映本次采集。
 * 注意：最小值预置为 0xFF、最大值为 0，便于第一次比较时正确更新。
 */
static void vendor_adc_reset_debug_counters(void)
{
    vendor_adc_debug_dma_half_irq_count = 0U;
    vendor_adc_debug_dma_full_irq_count = 0U;
    vendor_adc_debug_samples_emitted = 0U;
    vendor_adc_debug_z_irq_count = 0U;
    vendor_adc_debug_last_z_period_us = 0U;
    vendor_adc_debug_dma_transfer_error_count = 0U;
    vendor_adc_debug_dma_direct_error_count = 0U;
    vendor_adc_debug_dma_fifo_error_count = 0U;
    vendor_adc_debug_min = 0xFFU;
    vendor_adc_debug_max = 0U;
    vendor_adc_debug_last = 0U;
    vendor_adc_debug_sample_seen = 0U;
    /* [NEW] 每转计数/缺口统计随采集一起复位。 */
    vendor_adc_z_last_total = 0U;
    vendor_adc_first_z_sample = 0U;
    vendor_adc_valid_z_count = 0U;
    vendor_adc_z_count_valid = 0U;
    vendor_adc_debug_rev_samples = 0U;
    vendor_adc_debug_bad_rev_count = 0U;
    vendor_adc_debug_gap_samples = 0U;
    vendor_adc_debug_extra_samples = 0U;
    vendor_adc_z_last_completed = 0U;
    vendor_adc_rev_log.trigger_total = 0U;
    vendor_adc_rev_log.trigger_mismatch = 0U;
    vendor_adc_rev_log.in_flight = 0U;
    vendor_adc_rev_log.dma_bad_rev = 0U;
    vendor_adc_rev_log.count = 0U;
    vendor_adc_rev_log.peak = 0U;
    vendor_adc_rev_log.z_preemptions = 0U;
    vendor_adc_rev_log.dma_late = 0U;
}

/**
 * @brief 归一化“多少个编码器计数触发一次 ADC 采样”参数。
 *
 * @param trigger_counts 上层配置的触发计数；传 0 时使用默认值。
 * @return 实际用于 TIM2 周期的触发计数。
 */
static uint16_t vendor_adc_normalize_trigger_counts(uint16_t trigger_counts)
{
    if (trigger_counts == 0U) {
        return VENDOR_ADC_DEFAULT_TRIGGER_COUNTS;
    }

    return trigger_counts;
}

/**
 * [NEW] 触发分频数 -> TIM2 CH1 输入捕获预分频（每 N 个 B 相边沿捕获/触发一次）。
 *
 * @param trigger_counts 1/2/4/8，其它值按 1（每个边沿触发）处理。
 * @return TIM_ICPSC_DIVx 预分频值。
 */
static uint16_t vendor_adc_tim_ic_prescaler(uint16_t trigger_counts)
{
    switch (trigger_counts) {
    case 2U:
        return TIM_ICPSC_DIV2;
    case 4U:
        return TIM_ICPSC_DIV4;
    case 8U:
        return TIM_ICPSC_DIV8;
    default:
        return TIM_ICPSC_DIV1;
    }
}

/**
 * [NEW] 每转采样点数 -> 触发分频（编码器 B 相每转 4000 个边沿）。
 *
 * @param points_per_rev 每转采样点数（4000/2000/1000/500）。
 * @return 分频数 1/2/4/8；不支持的点数返回 0。
 */
static uint16_t vendor_adc_trigger_divider(uint16_t points_per_rev)
{
    switch (points_per_rev) {
    case VENDOR_ADC_DEFAULT_COUNTS_PER_REV: /* 4000 */
        return 1U;
    case 2000U:
        return 2U;
    case 1000U:
        return 4U;
    case 500U:
        return 8U;
    default:
        return 0U;
    }
}

/**
 * @brief 归一化转速统计周期参数。
 *
 * @param speed_update_ms 上层配置的统计周期，单位 ms；传 0 时使用默认值。
 * @return 实际用于转速上报的统计周期，单位 ms。
 */
static uint16_t vendor_adc_normalize_speed_ms(uint16_t speed_update_ms)
{
    if (speed_update_ms == 0U) {
        return VENDOR_ADC_DEFAULT_SPEED_MS;
    }

    return speed_update_ms;
}

/**
 * @brief 等待 DMA2 Stream0 真正关闭。
 *
 * STM32 DMA 禁用不是瞬时完成，重新配置或重启前必须等待硬件状态变为 DISABLE。
 */
static void vendor_adc_wait_dma_disabled(void)
{
    while (DMA_GetCmdStatus(DMA2_Stream0) != DISABLE) {
    }
}

/**
 * @brief 清除 DMA2 Stream0 所有相关挂起标志。
 *
 * 包含半传输、传输完成、传输错误、直接模式错误和 FIFO 错误标志。
 */
static void vendor_adc_clear_dma_pending(void)
{
    DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_HTIF0);
    DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_TCIF0);
    DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_TEIF0);
    DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_DMEIF0);
    DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_FEIF0);
}

/**
 * @brief 从 DMA 缓冲区取出一段采样并通过回调上送。
 *
 * @param source_offset DMA 缓冲区起始下标，0 表示前半区，VENDOR_ADC_DMA_HALF_SIZE 表示后半区。
 * @param sample_count 要上送的采样数量。
 *
 * ADC 配置为 8bit 分辨率，但 DMA 缓冲区用 uint16_t 承接 ADC_DR，因此这里只取低 8 位。
 */
static void vendor_adc_emit_dma_samples(uint32_t source_offset, uint32_t sample_count)
{
    uint32_t i;

    if ((vendor_adc_acquisition_active == 0U) || (vendor_adc_sample_handler == 0)) {
        return;
    }

    if (sample_count > VENDOR_ADC_DMA_HALF_SIZE) {
        sample_count = VENDOR_ADC_DMA_HALF_SIZE;
    }

    for (i = 0U; i < sample_count; i++) {
        vendor_adc_packed_samples[i] =
            (uint8_t)(vendor_adc_dma_buffer[source_offset + i] & 0xFFU);
        vendor_adc_debug_last = vendor_adc_packed_samples[i];
        if (vendor_adc_packed_samples[i] < vendor_adc_debug_min) {
            vendor_adc_debug_min = vendor_adc_packed_samples[i];
        }
        if (vendor_adc_packed_samples[i] > vendor_adc_debug_max) {
            vendor_adc_debug_max = vendor_adc_packed_samples[i];
        }
    }
    /* 取样过程中若下一边界已到，不能排除 DMA 正在覆盖本半区。 */
    if (((DMA2_Stream0->CR & DMA_SxCR_EN) != 0U) &&
        ((DMA2->LISR & (DMA_LISR_HTIF0 | DMA_LISR_TCIF0)) != 0U)) {
        vendor_adc_rev_log.dma_late++;
    }
    vendor_adc_debug_sample_seen = 1U;
    vendor_adc_debug_samples_emitted += sample_count;

    vendor_adc_sample_handler(vendor_adc_packed_samples,
                              sample_count,
                              vendor_adc_sample_context);
}

/**
 * @brief 停止采样前处理尚未清除的 DMA 半满/满中断数据。
 *
 * stop 时先把已经完成的半区数据送出，避免停止瞬间丢掉可用采样。
 */
static void vendor_adc_emit_dma_range(uint32_t source_offset, uint32_t sample_count)
{
    uint32_t contiguous_samples;
    uint32_t chunk_samples;

    source_offset %= VENDOR_ADC_DMA_BUFFER_SIZE;

    while (sample_count > 0U) {
        contiguous_samples = VENDOR_ADC_DMA_BUFFER_SIZE - source_offset;
        chunk_samples = sample_count;

        if (chunk_samples > contiguous_samples) {
            chunk_samples = contiguous_samples;
        }
        if (chunk_samples > VENDOR_ADC_DMA_HALF_SIZE) {
            chunk_samples = VENDOR_ADC_DMA_HALF_SIZE;
        }

        vendor_adc_emit_dma_samples(source_offset, chunk_samples);
        source_offset = (source_offset + chunk_samples) % VENDOR_ADC_DMA_BUFFER_SIZE;
        sample_count -= chunk_samples;
    }
}

/**
 * @brief 提交从“已上送游标”到 write_position 之间的全部采样。
 *
 * 正常中断路径和 stop 冲刷路径都会推进同一个游标，
 * 因此同一段 DMA 采样在停止采集时不会被重复提交。
 *
 * @param write_position DMA 当前写入位置（0 ~ VENDOR_ADC_DMA_BUFFER_SIZE-1）。
 */
static void vendor_adc_emit_until(uint32_t write_position)
{
    uint32_t sample_count;

    write_position %= VENDOR_ADC_DMA_BUFFER_SIZE;

    if (write_position >= vendor_adc_dma_emit_position) {
        sample_count = write_position - vendor_adc_dma_emit_position;
    } else {
        sample_count = (VENDOR_ADC_DMA_BUFFER_SIZE - vendor_adc_dma_emit_position) +
                       write_position;
    }

    if (sample_count > 0U) {
        vendor_adc_emit_dma_range(vendor_adc_dma_emit_position, sample_count);
        vendor_adc_dma_emit_position = write_position;
    }
}

/**
 * [NEW] 用 TIM5（1 MHz 自由运行）忙等指定微秒数。
 *
 * 仅用于 ADC 重新使能后的 tSTAB（约 3 us），等待时间极短；
 * 使用无符号差值可跨 32 位溢出点。调用前 TIM5 必须已运行。
 *
 * @param us 等待微秒数。
 */
static void vendor_adc_delay_us(uint32_t us)
{
    uint32_t start = TIM_GetCounter(TIM5);

    while ((uint32_t)(TIM_GetCounter(TIM5) - start) < us) {
    }
}

/**
 * @brief 在 Z 中断入口抓取 DMA 进度，避免先计算转速造成可变延迟。
 * Z 可打断 DMA，包括计数已更新但中断标志未清的瞬间，不能再用 TC 补圈。
 * 以已登记的 512 点边界为锚，按 1024 点环形位置计算增量。NDTR=0 与
 * 自动重装后的 1024 对应同一位置。若两半均积压则另报溢出，不放行。
 */
static uint32_t vendor_adc_completed_sample_total(void)
{
    uint32_t position = VENDOR_ADC_DMA_BUFFER_SIZE - DMA2_Stream0->NDTR;
    uint32_t base = (vendor_adc_debug_dma_half_irq_count +
                     vendor_adc_debug_dma_full_irq_count) * VENDOR_ADC_DMA_HALF_SIZE;

    return base + ((position - base) & (VENDOR_ADC_DMA_BUFFER_SIZE - 1U));
}

/* TIM3 为 16 位，每个有效 Z 沿扩展一次。正常间隔最多 4000 点。
 * 长时间缺 Z 导致计数不可信时，与独立 DMA 总数不符会锁存错误。 */
static uint32_t vendor_adc_trigger_total(void)
{
    uint32_t cnt = TIM3->CNT;
    uint32_t last = vendor_adc_z_last_total;
    return last + (uint16_t)(cnt - last);
}

/** @brief 每对有效 Z 沿应相隔一圈，保留原始偏差，不能用正负抵消掩盖漏点。 */
static void vendor_adc_update_rev_count(uint32_t total, uint32_t completed)
{
    uint32_t delta;
    uint32_t target = vendor_adc_counts_per_rev;
    uint32_t expected;
    uint32_t elapsed;
    uint32_t offset;

    if ((vendor_adc_acquisition_active == 0U) || ((TIM2->CR1 & TIM_CR1_CEN) == 0U) ||
        ((TIM2->CCER & TIM_CCER_CC1E) == 0U)) {
        return;
    }
    /* Z 落在转换或搬运期间时，触发数可领先 DMA 一点。圈长仍严格检查。 */
    if ((total - completed) == 1U) {
        vendor_adc_rev_log.in_flight++;
    } else if (total != completed) {
        vendor_adc_rev_log.trigger_mismatch++;
    }
    if ((vendor_adc_z_count_valid != 0U) &&
        ((completed - vendor_adc_z_last_completed) != target)) {
        vendor_adc_rev_log.dma_bad_rev++;
    }
    vendor_adc_z_last_completed = completed;
    vendor_adc_valid_z_count++;
    if (vendor_adc_z_count_valid == 0U) {
        vendor_adc_first_z_sample = total;
        vendor_adc_z_last_total = total;
        vendor_adc_z_count_valid = 1U;
        return;
    }

    delta = total - vendor_adc_z_last_total;
    vendor_adc_z_last_total = total;
    vendor_adc_debug_rev_samples = delta;

    if (delta != target) {
        uint32_t index = vendor_adc_valid_z_count - 1U;
        vendor_adc_debug_bad_rev_count++;
        if (target > delta) {
            vendor_adc_debug_gap_samples += target - delta;
        } else {
            vendor_adc_debug_extra_samples += delta - target;
        }

        expected = index * target;
        elapsed = total - vendor_adc_first_z_sample;
        offset = (elapsed >= expected) ? elapsed - expected : expected - elapsed;
        if (offset > vendor_adc_rev_log.peak) {
            vendor_adc_rev_log.peak = offset;
        }
        if (vendor_adc_rev_log.count < VENDOR_ADC_REV_LOG_SIZE) {
            vendor_adc_rev_event_t *event = &vendor_adc_rev_log.events[vendor_adc_rev_log.count++];
            event->index = index;
            event->samples = delta;
        }
    }
}

/**
 * @brief 配置 GPIOA0/A1 为 TIM2 编码器输入，GPIOA2 为 ADC 模拟输入。
 */
static void vendor_adc_config_gpio(void)
{
    GPIO_InitTypeDef gpio;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOA | RCC_AHB1Periph_GPIOB, ENABLE);

    /* PA5 为 TIM2_CH1，只有上升沿会推进采样分频计数。 */
    gpio.GPIO_Pin = VENDOR_ADC_PHASE_B_PIN;
    gpio.GPIO_Mode = GPIO_Mode_AF;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd = GPIO_PuPd_NOPULL;
    GPIO_Init(VENDOR_ADC_GPIO_PORT, &gpio);
    GPIO_PinAFConfig(GPIOA, GPIO_PinSource5, GPIO_AF_TIM2);

    /* PA4 仍保留为 A 相电平输入，但该引脚不具备定时器输入功能。 */
    gpio.GPIO_Pin = VENDOR_ADC_PHASE_A_PIN;
    gpio.GPIO_Mode = GPIO_Mode_IN;
    gpio.GPIO_PuPd = GPIO_PuPd_NOPULL;
    GPIO_Init(GPIOA, &gpio);

    gpio.GPIO_Pin = VENDOR_ADC_ANALOG_PIN;
    gpio.GPIO_Mode = GPIO_Mode_AIN;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd = GPIO_PuPd_NOPULL;
    GPIO_Init(VENDOR_ADC_GPIO_PORT, &gpio);

    /* PB11 使能新板的 3 V 电源轨，初始化后保持使能。 */
    GPIO_ResetBits(GPIOB, GPIO_Pin_11);
    gpio.GPIO_Pin = GPIO_Pin_11;
    gpio.GPIO_Mode = GPIO_Mode_OUT;
    gpio.GPIO_Speed = GPIO_Speed_2MHz;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd = GPIO_PuPd_NOPULL;
    GPIO_Init(GPIOB, &gpio);
    GPIO_SetBits(GPIOB, GPIO_Pin_11);

    /* PB12 接收 U8 输出的低电平有效 Z 相脉冲。 */
    gpio.GPIO_Pin = GPIO_Pin_12;
    gpio.GPIO_Mode = GPIO_Mode_IN;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd = GPIO_PuPd_NOPULL;
    GPIO_Init(GPIOB, &gpio);
}

/**
 * @brief Route each PA5 rising edge through TIM2_CH1/TRGO to the ADC trigger.
 *
 * @param trigger_counts 编码器累计多少个计数产生一次更新事件/TRGO。
 *
 * Channel 1 directly captures TI1/PA5.  TIM2 compare-pulse TRGO emits a pulse
 * whenever CC1IF is set, including an input-capture event.
 * [NEW] trigger_counts 现在生效：1=每个上升沿、2=每 2 个上升沿（2000 点/转）、
 * 4/8 分别对应 1000/500 点/转，通过 TIM2 CH1 输入捕获预分频实现。
 */
static void vendor_adc_config_tim2_single_edge(uint16_t trigger_counts)
{
    TIM_TimeBaseInitTypeDef time_base;
    TIM_ICInitTypeDef input_capture;

    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM2, ENABLE);

    TIM_Cmd(TIM2, DISABLE);
    TIM_DeInit(TIM2);

    time_base.TIM_Prescaler = 0U;
    time_base.TIM_CounterMode = TIM_CounterMode_Up;
    time_base.TIM_Period = 0xFFFFFFFFU;
    time_base.TIM_ClockDivision = TIM_CKD_DIV1;
    time_base.TIM_RepetitionCounter = 0U;
    TIM_TimeBaseInit(TIM2, &time_base);

    /*
     * CH1 直接捕获 TI1（PA5）。MMS=011 选择比较脉冲作为主输出，
     * 因此每次 CC1 输入捕获事件都会产生一个 TIM2_TRGO 脉冲送给 ADC1。
     * TIM2 本身自由运行；PA5 是输入事件，不作为计数器时钟。
     */
    TIM_InternalClockConfig(TIM2);
    TIM_ICStructInit(&input_capture);
    input_capture.TIM_Channel = TIM_Channel_1;
    input_capture.TIM_ICPolarity = TIM_ICPolarity_Rising;
    input_capture.TIM_ICSelection = TIM_ICSelection_DirectTI;
    input_capture.TIM_ICPrescaler = vendor_adc_tim_ic_prescaler(trigger_counts);
    input_capture.TIM_ICFilter = 0U;
    TIM_ICInit(TIM2, &input_capture);
    TIM_CCxCmd(TIM2, TIM_Channel_1, TIM_CCx_Disable);
    TIM_SelectOutputTrigger(TIM2, TIM_TRGOSource_OC1);

    TIM_ClearFlag(TIM2, TIM_FLAG_CC1 | TIM_FLAG_CC1OF | TIM_FLAG_Update);
    TIM_ITConfig(TIM2, TIM_IT_CC1 | TIM_IT_Update, DISABLE);
    NVIC_DisableIRQ(TIM2_IRQn);
    TIM_SetCounter(TIM2, 0U);

    /* RM0090 表 99：TIM3 ITR1 = TIM2_TRGO。与 ADC 共用分频后的硬件脉冲。
     * 复位后 PSC=0、ARR=0xffff，不启用中断、DMA 或新引脚。 */
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM3, ENABLE);
    TIM_DeInit(TIM3);
    TIM_ITRxExternalClockConfig(TIM3, TIM_TS_ITR1);
}

/**
 * @brief 把 TIM5 配置为 1 MHz、32 位自由运行计数器，用于 Z 相时间戳。
 *
 * 预分频 = 72 MHz / 1 MHz，周期设为最大值，计满后自然溢出回绕；
 * 计算时间差时使用无符号减法，可自动跨过溢出点。
 *
 * [NEW] TIM5 配置完成后立即启动，并且此后一直运行：
 * 采集开始时会重新清零，但停止采集不再关闭 TIM5。这样空闲时
 * PB12 Z 相中断仍然能测速，USART1 才能输出“只旋转、不采集”的 rpm。
 */
static void vendor_adc_config_tim5_timestamp(void)
{
    TIM_TimeBaseInitTypeDef time_base;

    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM5, ENABLE);

    TIM_Cmd(TIM5, DISABLE);
    TIM_DeInit(TIM5);

    time_base.TIM_Prescaler = VENDOR_TIM5_PRESCALER - 1U;
    time_base.TIM_CounterMode = TIM_CounterMode_Up;
    time_base.TIM_Period = 0xFFFFFFFFU;
    time_base.TIM_ClockDivision = TIM_CKD_DIV1;
    time_base.TIM_RepetitionCounter = 0U;
    TIM_TimeBaseInit(TIM5, &time_base);
    TIM_SetCounter(TIM5, 0U);
    TIM_Cmd(TIM5, ENABLE);
}

/** @brief 配置 PB12 下降沿 EXTI，接收低电平有效的 Z 相索引脉冲。 */
static void vendor_adc_config_z_irq(const vendor_stm32_encoder_adc_config_t *config)
{
    EXTI_InitTypeDef exti;
    NVIC_InitTypeDef nvic;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_SYSCFG, ENABLE);
    SYSCFG_EXTILineConfig(EXTI_PortSourceGPIOB, EXTI_PinSource12);

    EXTI_ClearITPendingBit(EXTI_Line12);
    exti.EXTI_Line = EXTI_Line12;
    exti.EXTI_Mode = EXTI_Mode_Interrupt;
    exti.EXTI_Trigger = EXTI_Trigger_Falling;
    exti.EXTI_LineCmd = ENABLE;
    EXTI_Init(&exti);

    nvic.NVIC_IRQChannel = EXTI15_10_IRQn;
    /* Z 可以抢占 DMA 的 512 点搬运，优先读取采样位置。 */
    nvic.NVIC_IRQChannelPreemptionPriority = config->irq_preempt_priority;
    nvic.NVIC_IRQChannelSubPriority = config->irq_sub_priority;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);
}

/**
 * @brief 配置 ADC1 使用的 DMA2 Stream0 环形搬运。
 *
 * @param config 初始化配置，使用其中的中断优先级字段。
 *
 * DMA 半满和满中断分别对应前半/后半缓冲区采样上送。
 */
static void vendor_adc_config_dma_irq(void)
{
    NVIC_InitTypeDef nvic;

    nvic.NVIC_IRQChannel = DMA2_Stream0_IRQn;
    nvic.NVIC_IRQChannelPreemptionPriority =
        VENDOR_ADC_DMA_IRQ_PREEMPT_PRIORITY;
    nvic.NVIC_IRQChannelSubPriority = VENDOR_ADC_DMA_IRQ_SUB_PRIORITY;
    nvic.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&nvic);
}

/**
 * @brief 配置 DMA2 Stream0：ADC_DR -> vendor_adc_dma_buffer 循环搬运。
 *
 * 半字宽度、内存自增、循环模式，并打开半满/满/错误中断。
 * 注意 NVIC 优先级分组必须在写优先级之前配置，见函数内注释。
 */
static void vendor_adc_config_dma(void)
{
    DMA_InitTypeDef dma;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_DMA2, ENABLE);
    /* 全工程统一分组，Z、ADC DMA、通信分别使用抢占级 0、1、2。 */
    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_2);

    DMA_Cmd(DMA2_Stream0, DISABLE);
    vendor_adc_wait_dma_disabled();
    DMA_DeInit(DMA2_Stream0);
    vendor_adc_clear_dma_pending();

    dma.DMA_Channel = DMA_Channel_0;
    dma.DMA_PeripheralBaseAddr = (uint32_t)&ADC1->DR;
    dma.DMA_Memory0BaseAddr = (uint32_t)vendor_adc_dma_buffer;
    dma.DMA_DIR = DMA_DIR_PeripheralToMemory;
    dma.DMA_BufferSize = VENDOR_ADC_DMA_BUFFER_SIZE;
    dma.DMA_PeripheralInc = DMA_PeripheralInc_Disable;
    dma.DMA_MemoryInc = DMA_MemoryInc_Enable;
    dma.DMA_PeripheralDataSize = DMA_PeripheralDataSize_HalfWord;
    dma.DMA_MemoryDataSize = DMA_MemoryDataSize_HalfWord;
    dma.DMA_Mode = DMA_Mode_Circular;
    dma.DMA_Priority = DMA_Priority_VeryHigh;
    dma.DMA_FIFOMode = DMA_FIFOMode_Disable;
    dma.DMA_FIFOThreshold = DMA_FIFOThreshold_HalfFull;
    dma.DMA_MemoryBurst = DMA_MemoryBurst_Single;
    dma.DMA_PeripheralBurst = DMA_PeripheralBurst_Single;
    DMA_Init(DMA2_Stream0, &dma);
    DMA_ITConfig(DMA2_Stream0, DMA_IT_HT | DMA_IT_TC | DMA_IT_TE | DMA_IT_DME, ENABLE);

    vendor_adc_config_dma_irq();
}

/**
 * @brief 配置 ADC1 为 TIM2_TRGO 上升沿触发的单通道 8bit 采样。
 *
 * ADC1_CH2 连接 GPIOA2，采样结果由 DMA 自动搬到 vendor_adc_dma_buffer。
 */
static void vendor_adc_config_adc1(void)
{
    ADC_CommonInitTypeDef common;
    ADC_InitTypeDef adc;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_ADC1, ENABLE);

    ADC_DeInit();

    common.ADC_Mode = ADC_Mode_Independent;
    common.ADC_Prescaler = ADC_Prescaler_Div2;
    common.ADC_DMAAccessMode = ADC_DMAAccessMode_Disabled;
    common.ADC_TwoSamplingDelay = ADC_TwoSamplingDelay_5Cycles;
    ADC_CommonInit(&common);

    adc.ADC_Resolution = ADC_Resolution_8b;
    adc.ADC_ScanConvMode = DISABLE;
    adc.ADC_ContinuousConvMode = DISABLE;
    adc.ADC_ExternalTrigConvEdge = ADC_ExternalTrigConvEdge_Rising;
    adc.ADC_ExternalTrigConv = ADC_ExternalTrigConv_T2_TRGO;
    adc.ADC_DataAlign = ADC_DataAlign_Right;
    adc.ADC_NbrOfConversion = 1U;
    ADC_Init(ADC1, &adc);

    ADC_RegularChannelConfig(ADC1, VENDOR_ADC_CHANNEL, 1U, VENDOR_ADC_SAMPLE_TIME);
    ADC_ITConfig(ADC1, ADC_IT_EOC, DISABLE);
    ADC_ITConfig(ADC1, ADC_IT_OVR, DISABLE);
    ADC_ClearITPendingBit(ADC1, ADC_IT_EOC);
    ADC_ClearITPendingBit(ADC1, ADC_IT_OVR);
    ADC_DMARequestAfterLastTransferCmd(ADC1, ENABLE);
    ADC_DMACmd(ADC1, ENABLE);
}

/**
 * @brief 初始化编码器触发 ADC 的全部 STM32 外设。
 *
 * @param config 采样触发计数、转速统计周期、编码器每转计数和中断优先级。
 * @return VENDOR_STM32_ENCODER_ADC_OK 表示 GPIO/TIM2/TIM3/TIM5/ADC/DMA 均已配置。
 */
vendor_stm32_encoder_adc_status_t vendor_stm32_encoder_adc_init(const vendor_stm32_encoder_adc_config_t *config)
{
    uint16_t speed_update_ms;

    if (config == 0) {
        return VENDOR_STM32_ENCODER_ADC_INVALID_PARAM;
    }

    vendor_adc_trigger_counts = vendor_adc_normalize_trigger_counts(config->trigger_counts_per_sample);
    speed_update_ms = vendor_adc_normalize_speed_ms(config->speed_update_ms);
    vendor_adc_counts_per_rev = (config->encoder_counts_per_rev != 0U) ?
                                (uint32_t)config->encoder_counts_per_rev :
                                VENDOR_ADC_DEFAULT_COUNTS_PER_REV;
    vendor_adc_z_resume_pending = 0U;
    vendor_adc_z_pause_tick = 0U;
    vendor_adc_acquisition_active = 0U;
    vendor_adc_dma_emit_position = 0U;
    vendor_adc_speed_update_ms = speed_update_ms;
    vendor_adc_latest_rpm = 0U;
    vendor_adc_speed_updated = 0U;
    vendor_adc_z_last_tick = 0U;
    vendor_adc_z_last_report_tick = 0U;
    vendor_adc_z_reference_valid = 0U;
    vendor_adc_reset_debug_counters();
    vendor_adc_speed_timeout_ticks = (uint32_t)speed_update_ms *
                                     (VENDOR_TIM5_TICK_HZ / 1000U);

    vendor_adc_config_gpio();
    vendor_adc_config_tim2_single_edge(vendor_adc_trigger_counts);
    vendor_adc_config_tim5_timestamp();
    vendor_adc_config_dma();
    vendor_adc_config_adc1();
    vendor_adc_config_z_irq(config);

    return VENDOR_STM32_ENCODER_ADC_OK;
}

/**
 * @brief 启动编码器触发 ADC 采样和转速统计。
 *
 * 启动顺序为 DMA -> TIM5 -> ADC -> TIM3 -> TIM2 -> CC1：保证在第一个 PA5 采样边沿到来之前，
 * 存储通道、ADC 转换和 Z 相时间戳都已经就绪。
 */
void vendor_stm32_encoder_adc_start(void)
{
    TIM_CCxCmd(TIM2, TIM_Channel_1, TIM_CCx_Disable);
    TIM_Cmd(TIM2, DISABLE);
    TIM_Cmd(TIM3, DISABLE);
    TIM_Cmd(TIM5, DISABLE);
    ADC_Cmd(ADC1, DISABLE);
    DMA_Cmd(DMA2_Stream0, DISABLE);
    vendor_adc_wait_dma_disabled();

    vendor_adc_latest_rpm = 0U;
    vendor_adc_speed_updated = 0U;
    vendor_adc_z_last_tick = 0U;
    vendor_adc_z_last_report_tick = 0U;
    vendor_adc_z_reference_valid = 0U;
    vendor_adc_dma_emit_position = 0U;
    vendor_adc_z_resume_pending = 0U;
    vendor_adc_acquisition_active = 1U;
    vendor_adc_reset_debug_counters();

    TIM_SetCounter(TIM2, 0U);
    TIM_SetCounter(TIM3, 0U);
    TIM_SetCounter(TIM5, 0U);
    TIM_ClearFlag(TIM2, TIM_FLAG_CC1 | TIM_FLAG_CC1OF | TIM_FLAG_Update);
    EXTI_ClearITPendingBit(EXTI_Line12);
    NVIC_ClearPendingIRQ(EXTI15_10_IRQn);
    ADC_ClearITPendingBit(ADC1, ADC_IT_EOC);
    ADC_ClearITPendingBit(ADC1, ADC_IT_OVR);
    vendor_adc_clear_dma_pending();
    NVIC_ClearPendingIRQ(DMA2_Stream0_IRQn);
    DMA_SetCurrDataCounter(DMA2_Stream0, VENDOR_ADC_DMA_BUFFER_SIZE);

    /*
     * USB 初始化在 ADC 初始化之后执行，会重新设置全局 NVIC 分组。
     * 因此每次启动采集时都重新配置一次 DMA 优先级，
     * 保证 DMA 始终能抢占优先级更低的 USB FS 中断。
     */
    vendor_adc_config_dma_irq();
    NVIC_EnableIRQ(DMA2_Stream0_IRQn);
    DMA_Cmd(DMA2_Stream0, ENABLE);
    TIM_Cmd(TIM5, ENABLE);
    ADC_Cmd(ADC1, ENABLE);
    /* [NEW] ADC 上电稳定（tSTAB 约 3 us）后再允许 TIM2 触发首次转换。 */
    vendor_adc_delay_us(VENDOR_ADC_STAB_TIME_US);
    TIM_Cmd(TIM3, ENABLE);
    TIM_Cmd(TIM2, ENABLE);
    TIM_CCxCmd(TIM2, TIM_Channel_1, TIM_CCx_Enable);
}

/**
 * @brief 停止采样，并吐出 DMA 中已产生但未上送的采样。
 *
 * 停止 TIM2/ADC/DMA，但保持 TIM5 运行：空闲时仍要用 Z 相测速。
 * 再补发 DMA 中尚未上送的尾部数据。
 */
void vendor_stm32_encoder_adc_stop(void)
{
    uint32_t write_position;
    uint32_t pending;

    vendor_adc_z_resume_pending = 0U;
    TIM_CCxCmd(TIM2, TIM_Channel_1, TIM_CCx_Disable);
    TIM_Cmd(TIM2, DISABLE);
    if (vendor_adc_acquisition_active != 0U) {
        /* 先关触发，留出末次转换和 DMA 搬运时间，再冻结计数。 */
        vendor_adc_delay_us(3U);
        TIM_Cmd(TIM3, DISABLE);
    }
    /*
     * [NEW] TIM5 保持运行：采集停止后仍然需要给 Z 相边沿打时间戳，
     * 这样空闲（只旋转、不采集）时 USART1 也能输出实际 rpm。
     *
     * 同时清掉采集期的 Z 相参考点和旧转速：如果探针中途停过，空闲
     * 测速会重新建立参考，避免拿“很久以前的边沿”算出一个错误的周期。
     * 探针仍在转时，下一个 Z 边沿会很快重新给出实际 rpm。
     */
    vendor_adc_z_reference_valid = 0U;
    vendor_adc_latest_rpm = 0U;
    vendor_adc_speed_updated = 0U;
    ADC_Cmd(ADC1, DISABLE);
    /*
     * 先冻结 DMA 中断。已经完成但尚未处理的采样区间，
     * 会在下面根据 NDTR 和保存的上送游标补发。
     */
    NVIC_DisableIRQ(DMA2_Stream0_IRQn);
    /* 软件关流也可置 TCIF，必须在关流前保存真实边界，关流后只取稳定 NDTR。 */
    pending = DMA2->LISR & (DMA_LISR_HTIF0 | DMA_LISR_TCIF0);
    DMA_Cmd(DMA2_Stream0, DISABLE);
    vendor_adc_wait_dma_disabled();

    if (vendor_adc_acquisition_active != 0U) {
        if (pending == (DMA_LISR_HTIF0 | DMA_LISR_TCIF0)) {
            vendor_adc_rev_log.dma_late++;
        }

        write_position =
            VENDOR_ADC_DMA_BUFFER_SIZE - DMA_GetCurrDataCounter(DMA2_Stream0);
        if (write_position >= VENDOR_ADC_DMA_BUFFER_SIZE) {
            write_position = 0U;
        }

        /*
         * 两个位置相等通常表示尾部为空。
         * 但如果关流前已有两个边界标志，说明 DMA 在上报中断之前已经完整跑完
         * 一整圈 1024 个采样，需要整圈补发。
         */
        if ((write_position == vendor_adc_dma_emit_position) &&
            (pending == (DMA_LISR_HTIF0 | DMA_LISR_TCIF0))) {
            vendor_adc_emit_dma_range(vendor_adc_dma_emit_position,
                                      VENDOR_ADC_DMA_BUFFER_SIZE);
        } else {
            vendor_adc_emit_until(write_position);
        }
        vendor_adc_rev_log.trigger_total = vendor_adc_trigger_total();
        if (vendor_adc_rev_log.trigger_total != vendor_adc_debug_samples_emitted) {
            vendor_adc_rev_log.trigger_mismatch++;
        }
    }

    vendor_adc_acquisition_active = 0U;
    vendor_adc_clear_dma_pending();
    NVIC_ClearPendingIRQ(DMA2_Stream0_IRQn);
}

/**
 * @brief 暂停新的 ADC 采样，但保持转速计数连续。
 *
 * 关闭 CC1 采样入口和 ADC，TIM2/TIM5 继续运行，避免 USB 背压期间丢失转速计数。
 * [NEW] 置 resume_pending 并记下 TIM5 时间戳：恢复时先等下一个有效 Z 沿
 * （Z 对齐），若 500 ms 内无 Z 脉冲（停转/传感器故障）则兜底恢复。
 */
void vendor_stm32_encoder_adc_pause(void)
{
    TIM_CCxCmd(TIM2, TIM_Channel_1, TIM_CCx_Disable);
    vendor_adc_delay_us(3U);
    ADC_Cmd(ADC1, DISABLE);
    vendor_adc_z_resume_pending = 1U;
    vendor_adc_z_pause_tick = TIM_GetCounter(TIM5);
}

/**
 * [NEW] 恢复 pause 后的 ADC 采样（Z 对齐 + tSTAB）。
 *
 * 暂停后默认等待下一个有效 Z 相沿（由 Z 中断清 resume_pending）再恢复，
 * 使背压停顿后的数据段尽量从整转边界开始；超过 VENDOR_Z_RESUME_TIMEOUT_US
 * 仍没有 Z 沿则强制恢复，避免停转时永久卡在暂停态。
 * 恢复时先清残留标志、使能 ADC、等待约 3 us tSTAB，再重新打开 TIM2 触发，
 * 避免稳定期内触发产生异常首样。
 *
 * @return VENDOR_STM32_ENCODER_ADC_BUSY 表示仍在等 Z 沿；OK 表示已恢复。
 */
vendor_stm32_encoder_adc_status_t vendor_stm32_encoder_adc_resume(void)
{
    if (vendor_adc_z_resume_pending != 0U) {
        if ((uint32_t)(TIM_GetCounter(TIM5) - vendor_adc_z_pause_tick) <
            VENDOR_Z_RESUME_TIMEOUT_US) {
            return VENDOR_STM32_ENCODER_ADC_BUSY;
        }
        vendor_adc_z_resume_pending = 0U;
    }

    TIM_Cmd(TIM2, DISABLE);
    ADC_ClearITPendingBit(ADC1, ADC_IT_EOC);
    ADC_ClearITPendingBit(ADC1, ADC_IT_OVR);
    ADC_Cmd(ADC1, ENABLE);
    vendor_adc_delay_us(VENDOR_ADC_STAB_TIME_US);
    /* 清掉 TIM2 挂起的捕获标志，避免重新使能瞬间产生多余的 TRGO 脉冲。 */
    TIM_ClearFlag(TIM2, TIM_FLAG_CC1 | TIM_FLAG_CC1OF);
    TIM_Cmd(TIM2, ENABLE);
    TIM_CCxCmd(TIM2, TIM_Channel_1, TIM_CCx_Enable);
    return VENDOR_STM32_ENCODER_ADC_OK;
}

/**
 * [NEW] 设置每转采样点数：改 TIM2 CH1 输入捕获预分频 + 每转期望样本数。
 *
 * 只允许在未采集状态（TIM2 停止）调用；TIM_ICPSC_DIV2 时每 2 个 B 相上升沿
 * 产生一次 CC1IF/TRGO，ADC 触发由 4000 次/转变为 2000 次/转。
 *
 * @param points_per_rev 每转采样点数（4000/2000/1000/500）。
 * @return OK 表示已应用；BUSY 表示正在采集；INVALID_PARAM 表示不支持的数值。
 */
vendor_stm32_encoder_adc_status_t vendor_stm32_encoder_adc_set_points_per_rev(uint16_t points_per_rev)
{
    uint16_t divider = vendor_adc_trigger_divider(points_per_rev);

    if (divider == 0U) {
        return VENDOR_STM32_ENCODER_ADC_INVALID_PARAM;
    }
    if ((vendor_adc_acquisition_active != 0U) ||
        ((TIM2->CR1 & TIM_CR1_CEN) != 0U)) {
        return VENDOR_STM32_ENCODER_ADC_BUSY;
    }

    vendor_adc_trigger_counts = divider;
    vendor_adc_counts_per_rev = (uint32_t)points_per_rev;
    TIM_SetIC1Prescaler(TIM2, vendor_adc_tim_ic_prescaler(divider));
    return VENDOR_STM32_ENCODER_ADC_OK;
}

/**
 * [NEW] 控制 PB11 使能引脚。
 *
 * PB11 已在 vendor_adc_config_gpio() 中配置为推挽输出，上电默认高电平。
 * 这里只改变输出电平，不重新配置 GPIO，也不影响 ADC/DMA/USB。
 */
void vendor_stm32_encoder_adc_set_enable_pin(uint8_t high)
{
    if (high != 0U) {
        GPIO_SetBits(GPIOB, GPIO_Pin_11);
    } else {
        GPIO_ResetBits(GPIOB, GPIO_Pin_11);
    }
}

/**
 * @brief 注册采样字节上送回调。
 *
 * @param handler DMA 采到数据后调用的回调函数。
 * @param context 回调上下文，会原样传回 handler。
 */
void vendor_stm32_encoder_adc_set_sample_handler(vendor_stm32_encoder_adc_sample_handler_t handler,
                                                 void *context)
{
    vendor_adc_sample_handler = handler;
    vendor_adc_sample_context = context;
}

/**
 * @brief 读取最近一次转速统计结果。
 *
 * @param speed 输出参数，保存 rpm 和 updated 标志。
 * @return VENDOR_STM32_ENCODER_ADC_OK 表示读取成功。
 *
 * updated 是一次性标志，读取后会清零。
 */
vendor_stm32_encoder_adc_status_t vendor_stm32_encoder_adc_get_speed_update(vendor_stm32_encoder_adc_speed_t *speed)
{
    uint32_t now;

    if (speed == 0) {
        return VENDOR_STM32_ENCODER_ADC_INVALID_PARAM;
    }

    /*
     * 超时判断必须与 Z 相中断互斥。否则中断可能在主循环读取 now 之后
     * 才更新 last_tick，无符号减法会得到一个巨大的超时值，
     * 导致转速短暂误报为 0。
     */
    INTX_DISABLE();

    /* 一个上报周期内没有新的 Z 相边沿，就认为转子已经停转。 */
    if ((vendor_adc_acquisition_active != 0U) &&
        (vendor_adc_z_reference_valid != 0U) &&
        (vendor_adc_latest_rpm != 0U) &&
        (vendor_adc_speed_timeout_ticks != 0U)) {
        now = TIM_GetCounter(TIM5);
        if ((uint32_t)(now - vendor_adc_z_last_tick) > vendor_adc_speed_timeout_ticks) {
            vendor_adc_latest_rpm = 0U;
            vendor_adc_speed_updated = 1U;
            vendor_adc_z_reference_valid = 0U;
        }
    }

    speed->rpm = vendor_adc_latest_rpm;
    speed->updated = vendor_adc_speed_updated;
    vendor_adc_speed_updated = 0U;

    INTX_ENABLE();

    return VENDOR_STM32_ENCODER_ADC_OK;
}

/**
 * @brief 拷贝一份当前采集诊断快照，供 USART 调试遥测使用。
 *
 * 复制期间若发生 Z 或 DMA 边界中断则重读，避免主循环频繁屏蔽 Z。
 * 只允许在主循环上下文调用，不要在中断里调用。
 *
 * @param debug 输出参数，保存时间戳、中断计数、ADC 极值、硬件状态等。
 */
void vendor_stm32_encoder_adc_get_debug(vendor_stm32_encoder_adc_debug_t *debug)
{
    uint32_t now;

    if (debug == 0) {
        return;
    }

    /* 仅疑似停转时进入短临界区，重读时间以排除刚到的 Z 沿。 */
    now = TIM5->CNT;
    if ((vendor_adc_z_reference_valid != 0U) &&
        (vendor_adc_latest_rpm != 0U) &&
        (vendor_adc_speed_timeout_ticks != 0U) &&
        ((uint32_t)(now - vendor_adc_z_last_tick) > vendor_adc_speed_timeout_ticks)) {
        INTX_DISABLE();
        now = TIM5->CNT;
        if ((uint32_t)(now - vendor_adc_z_last_tick) > vendor_adc_speed_timeout_ticks) {
            vendor_adc_latest_rpm = 0U;
            vendor_adc_z_reference_valid = 0U;
        }
        INTX_ENABLE();
    }
    do {
        debug->z_irq_count = vendor_adc_debug_z_irq_count;
        debug->dma_half_irq_count = vendor_adc_debug_dma_half_irq_count;
        debug->dma_full_irq_count = vendor_adc_debug_dma_full_irq_count;
        debug->timestamp_us = TIM5->CNT;
        debug->rpm = vendor_adc_latest_rpm;
        debug->samples_emitted = vendor_adc_debug_samples_emitted;
        debug->last_z_period_us = vendor_adc_debug_last_z_period_us;
        debug->dma_transfer_error_count = vendor_adc_debug_dma_transfer_error_count;
        debug->dma_direct_error_count = vendor_adc_debug_dma_direct_error_count;
        debug->dma_fifo_error_count = vendor_adc_debug_dma_fifo_error_count;
        debug->dma_remaining = (uint16_t)DMA_GetCurrDataCounter(DMA2_Stream0);
        debug->tim2_capture1 = TIM2->CCR1;
        debug->tim2_capture_seen = ((TIM2->SR & TIM_SR_CC1IF) != 0U) ? 1U : 0U;
        debug->tim2_capture_overflow = ((TIM2->SR & TIM_SR_CC1OF) != 0U) ? 1U : 0U;
        debug->adc_min = vendor_adc_debug_min;
        debug->adc_max = vendor_adc_debug_max;
        debug->adc_last = vendor_adc_debug_last;
        debug->adc_sample_seen = vendor_adc_debug_sample_seen;
        debug->adc_overrun = ((ADC1->SR & ADC_SR_OVR) != 0U) ? 1U : 0U;
        debug->acquisition_active = vendor_adc_acquisition_active;
        debug->adc_enabled = ((ADC1->CR2 & ADC_CR2_ADON) != 0U) ? 1U : 0U;
        debug->dma_enabled = ((DMA2_Stream0->CR & DMA_SxCR_EN) != 0U) ? 1U : 0U;
        debug->tim2_enabled = ((TIM2->CR1 & TIM_CR1_CEN) != 0U) ? 1U : 0U;
        debug->phase_b_level =
            (GPIO_ReadInputDataBit(GPIOA, VENDOR_ADC_PHASE_B_PIN) != Bit_RESET) ? 1U : 0U;
        /* [NEW] Z 相每转样本数 / 坏圈 / 缺口 / 多触发统计快照。 */
        debug->rev_samples = vendor_adc_debug_rev_samples;
        debug->bad_rev_count = vendor_adc_debug_bad_rev_count;
        debug->gap_samples = vendor_adc_debug_gap_samples;
        debug->extra_samples = vendor_adc_debug_extra_samples;
        debug->valid_z_count = vendor_adc_valid_z_count;
        debug->first_z_sample = vendor_adc_first_z_sample;
        debug->last_z_sample = vendor_adc_z_last_total;
    } while ((debug->z_irq_count != vendor_adc_debug_z_irq_count) ||
             (debug->dma_half_irq_count != vendor_adc_debug_dma_half_irq_count) ||
             (debug->dma_full_irq_count != vendor_adc_debug_dma_full_irq_count));
}

/**
 * @brief ADC1 中断处理函数。
 *
 * 当前 ADC 采样数据由 DMA 处理，这里只清除 EOC/OVR 标志，防止中断挂死。
 */
void vendor_stm32_encoder_adc_adc_irq_handler(void)
{
    if (ADC_GetITStatus(ADC1, ADC_IT_EOC) != RESET) {
        ADC_ClearITPendingBit(ADC1, ADC_IT_EOC);
    }

    if (ADC_GetITStatus(ADC1, ADC_IT_OVR) != RESET) {
        ADC_ClearITPendingBit(ADC1, ADC_IT_OVR);
    }
}

/**
 * @brief DMA2 Stream0 中断处理函数。
 *
 * 半满中断上送 DMA 缓冲区前半段，传输完成中断上送后半段；
 * 错误类标志这里只清除，后续如需统计错误可在这里扩展。
 */
void vendor_stm32_encoder_adc_dma_irq_handler(void)
{
    uint32_t pending = DMA2->LISR;
    uint32_t half_pending = pending & DMA_LISR_HTIF0;
    uint32_t complete_pending = pending & DMA_LISR_TCIF0;

    if (half_pending != 0U) {
        vendor_adc_debug_dma_half_irq_count++;
        DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_HTIF0);
    }
    if (complete_pending != 0U) {
        vendor_adc_debug_dma_full_irq_count++;
        DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_TCIF0);
    }

    /* 半满和满标志积压时，最早的样本可能已被覆盖。保留诊断数据并拒绝放行。 */
    if ((half_pending != 0U) && (complete_pending != 0U)) {
        vendor_adc_rev_log.dma_late++;
    }
    if (vendor_adc_dma_emit_position < VENDOR_ADC_DMA_HALF_SIZE) {
        if (half_pending != 0U) {
            vendor_adc_emit_until(VENDOR_ADC_DMA_HALF_SIZE);
        }
        if (complete_pending != 0U) {
            vendor_adc_emit_until(0U);
        }
    } else {
        if (complete_pending != 0U) {
            vendor_adc_emit_until(0U);
        }
        if (half_pending != 0U) {
            vendor_adc_emit_until(VENDOR_ADC_DMA_HALF_SIZE);
        }
    }

    if (DMA_GetITStatus(DMA2_Stream0, DMA_IT_TEIF0) != RESET) {
        vendor_adc_debug_dma_transfer_error_count++;
        DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_TEIF0);
    }

    if (DMA_GetITStatus(DMA2_Stream0, DMA_IT_DMEIF0) != RESET) {
        vendor_adc_debug_dma_direct_error_count++;
        DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_DMEIF0);
    }

    if (DMA_GetITStatus(DMA2_Stream0, DMA_IT_FEIF0) != RESET) {
        vendor_adc_debug_dma_fifo_error_count++;
        DMA_ClearITPendingBit(DMA2_Stream0, DMA_IT_FEIF0);
    }
}

/**
 * @brief 保留的 TIM2 更新中断转接函数。
 *
 * TIM2 的 CC2/更新中断当前未使能；ADC 触发完全由硬件链路完成。
 */
void vendor_stm32_encoder_adc_tim_irq_handler(void)
{
    TIM_ClearITPendingBit(TIM2, TIM_IT_Update);
}

/**
 * @brief 保留的 TIM3 中断入口，仅为兼容启动向量表，当前版本不会进入。
 */
void vendor_stm32_encoder_adc_speed_irq_handler(void)
{
}

/**
 * @brief PB12 Z 相中断：用 TIM5 时间戳测量转一圈的时间。
 *
 * 当前原理图中 U8 为低电平有效接收器，因此 EXTI12 配置为下降沿触发。
 * 第一个边沿只建立参考点；之后每个有效边沿都会更新内部 rpm 值。
 */
void vendor_stm32_encoder_adc_z_irq_handler(void)
{
    uint32_t now;
    uint32_t period_ticks;
    uint32_t total;
    uint32_t completed;

    if ((EXTI->PR & EXTI_Line12) == 0U) {
        return;
    }

    total = vendor_adc_trigger_total();
    completed = vendor_adc_completed_sample_total();
    now = TIM5->CNT;
    EXTI->PR = EXTI_Line12;

    /*
     * [NEW] 空闲时也测速：上位机需要在“只旋转、不采集”时显示 rpm。
     * 采集相关的计数器会在 start() 中统一清零，空闲边沿不会污染采集统计。
     */
    vendor_adc_debug_z_irq_count++;
    if ((vendor_adc_acquisition_active != 0U) && (NVIC_GetActive(DMA2_Stream0_IRQn) != 0U)) {
        vendor_adc_rev_log.z_preemptions++;
    }

    if (vendor_adc_z_reference_valid == 0U) {
        vendor_adc_z_last_tick = now;
        vendor_adc_z_last_report_tick = now;
        vendor_adc_z_reference_valid = 1U;
        /* 采集期第一个有效 Z 沿建立硬件触发计数基准。 */
        vendor_adc_update_rev_count(total, completed);
        return;
    }

    period_ticks = now - vendor_adc_z_last_tick;
    if (period_ticks < VENDOR_Z_MIN_PERIOD_TICKS) {
        return;
    }

    vendor_adc_z_last_tick = now;
    vendor_adc_debug_last_z_period_us = period_ticks;
    vendor_adc_latest_rpm = (60U * VENDOR_TIM5_TICK_HZ) / period_ticks;

    /* [NEW] 有效 Z 沿：统计上一转样本数/缺口，并解除背压暂停的 Z 对齐恢复。 */
    if (vendor_adc_acquisition_active != 0U) {
        vendor_adc_update_rev_count(total, completed);
        vendor_adc_z_resume_pending = 0U;
    }

    /* 每转都重新计算转速，但上报仍遵循原有的 USB 周期（speed_update_ms）。 */
    if ((uint32_t)(now - vendor_adc_z_last_report_tick) >=
        ((uint32_t)vendor_adc_speed_update_ms * (VENDOR_TIM5_TICK_HZ / 1000U))) {
        vendor_adc_z_last_report_tick = now;
        vendor_adc_speed_updated = 1U;
    }
}
