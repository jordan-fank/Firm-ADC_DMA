/**
 * @file vendor_stm32_bh1750.c
 * @brief 驱动层：STM32F407 I2C1（PB6/PB7）读取 BH1750 / GY-302 光照传感器。
 *
 * 硬件连接（GY-302 模块 J1）：
 *   - PB6 = I2C1_SCL（AF4，开漏上拉）；
 *   - PB7 = I2C1_SDA（AF4，开漏上拉）；
 *   - 模块自带 4.7k 上拉到模块 3.3V，ADDR 接地 -> 7 位地址 0x23（写 0x46/读 0x47）。
 *
 * 驱动要点：
 *   1. I2C1 使用 100 kHz 标准模式，所有等待都有超时，避免总线异常卡死主循环；
 *   2. init 写入 Power On（0x01）和 Continuous H-Resolution（0x10），之后
 *      传感器每约 120 ms 自动更新数据寄存器，read_raw 直接读 2 字节大端；
 *   3. 一次通信失败后 SERVICE 层会重新调用 init 复位总线并重新启动测量。
 */

#include "vendor_stm32_bh1750.h"

#include "stm32f4xx.h"
#include "stm32f4xx_gpio.h"
#include "stm32f4xx_i2c.h"
#include "stm32f4xx_rcc.h"

#define VENDOR_BH1750_I2C               I2C1
#define VENDOR_BH1750_CLOCK_HZ          100000U
#define VENDOR_BH1750_ADDR_WRITE        0x46U   /* 7 位地址 0x23 << 1 */
#define VENDOR_BH1750_ADDR_READ         0x47U
#define VENDOR_BH1750_CMD_POWER_ON      0x01U
#define VENDOR_BH1750_CMD_CONT_H_RES    0x10U
/*
 * [NEW] 等待标志位的循环上限从 200000 缩短到 10000。
 * 100 kHz I2C 一次字节传输约 90 us，正常标志等待远小于 1 ms；
 * 144 MHz 下 10000 次轮询约 1~2 ms，避免传感器缺失/总线异常时一次超时
 * 把主循环卡住 20~30 ms（10k rpm 时足以触发采样队列暂停）。
 */
#define VENDOR_BH1750_TIMEOUT_LOOPS     10000U

/**
 * @brief 等待 I2C 标志位达到期望状态，超时返回 0。
 */
static uint8_t vendor_bh1750_wait_flag(uint32_t flag, FlagStatus wanted)
{
    uint32_t loops = VENDOR_BH1750_TIMEOUT_LOOPS;

    while (loops > 0U) {
        if (I2C_GetFlagStatus(VENDOR_BH1750_I2C, flag) == wanted) {
            return 1U;
        }
        loops--;
    }
    return 0U;
}

/**
 * [NEW] 等待地址阶段结束：ADDR 置位表示从机应答，AF 置位表示 NACK。
 *
 * 提前识别 NACK 可立即返回失败，不必等满超时循环；
 * 返回前读取 SR1/SR2 清除标志，AF 位清除后由调用方的 recover 复位总线。
 *
 * @return 1 表示地址已应答；0 表示 NACK 或超时。
 */
static uint8_t vendor_bh1750_wait_addr(void)
{
    uint32_t loops = VENDOR_BH1750_TIMEOUT_LOOPS;

    while (loops > 0U) {
        if (I2C_GetFlagStatus(VENDOR_BH1750_I2C, I2C_FLAG_ADDR) == SET) {
            return 1U;
        }
        if (I2C_GetFlagStatus(VENDOR_BH1750_I2C, I2C_FLAG_AF) == SET) {
            I2C_ClearFlag(VENDOR_BH1750_I2C, I2C_FLAG_AF);
            return 0U;
        }
        loops--;
    }
    return 0U;
}

/**
 * @brief 复位 I2C1 外设到空闲状态（通信失败后调用）。
 */
static void vendor_bh1750_i2c_recover(void)
{
    I2C_GenerateSTOP(VENDOR_BH1750_I2C, ENABLE);
    I2C_SoftwareResetCmd(VENDOR_BH1750_I2C, ENABLE);
    I2C_SoftwareResetCmd(VENDOR_BH1750_I2C, DISABLE);
    I2C_Cmd(VENDOR_BH1750_I2C, ENABLE);
}

/**
 * @brief 配置 PB6/PB7 为 I2C1 复用开漏，并初始化 I2C1 为 100 kHz。
 */
static void vendor_bh1750_i2c_init(void)
{
    GPIO_InitTypeDef gpio;
    I2C_InitTypeDef i2c;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOB, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_I2C1, ENABLE);

    gpio.GPIO_Pin = GPIO_Pin_6 | GPIO_Pin_7;
    gpio.GPIO_Mode = GPIO_Mode_AF;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_OType = GPIO_OType_OD;
    gpio.GPIO_PuPd = GPIO_PuPd_UP;
    GPIO_Init(GPIOB, &gpio);
    GPIO_PinAFConfig(GPIOB, GPIO_PinSource6, GPIO_AF_I2C1);
    GPIO_PinAFConfig(GPIOB, GPIO_PinSource7, GPIO_AF_I2C1);

    I2C_DeInit(VENDOR_BH1750_I2C);
    I2C_StructInit(&i2c);
    i2c.I2C_ClockSpeed = VENDOR_BH1750_CLOCK_HZ;
    i2c.I2C_Mode = I2C_Mode_I2C;
    i2c.I2C_DutyCycle = I2C_DutyCycle_2;
    i2c.I2C_OwnAddress1 = 0U;
    i2c.I2C_Ack = I2C_Ack_Enable;
    i2c.I2C_AcknowledgedAddress = I2C_AcknowledgedAddress_7bit;
    I2C_Init(VENDOR_BH1750_I2C, &i2c);
    I2C_Cmd(VENDOR_BH1750_I2C, ENABLE);
}

/**
 * @brief 向 BH1750 写 1 字节命令。
 */
static platform_status_t vendor_bh1750_write_cmd(uint8_t cmd)
{
    if (vendor_bh1750_wait_flag(I2C_FLAG_BUSY, RESET) == 0U) {
        return PLATFORM_BUSY;
    }

    I2C_GenerateSTART(VENDOR_BH1750_I2C, ENABLE);
    if (vendor_bh1750_wait_flag(I2C_FLAG_SB, SET) == 0U) {
        return PLATFORM_BUSY;
    }

    I2C_Send7bitAddress(VENDOR_BH1750_I2C, VENDOR_BH1750_ADDR_WRITE,
                        I2C_Direction_Transmitter);
    if (vendor_bh1750_wait_addr() == 0U) {
        return PLATFORM_BUSY;
    }
    /* 读 SR1 后再读 SR2，清除 ADDR 标志。 */
    (void)I2C_ReadRegister(VENDOR_BH1750_I2C, I2C_Register_SR1);
    (void)I2C_ReadRegister(VENDOR_BH1750_I2C, I2C_Register_SR2);

    if (vendor_bh1750_wait_flag(I2C_FLAG_TXE, SET) == 0U) {
        return PLATFORM_BUSY;
    }
    I2C_SendData(VENDOR_BH1750_I2C, cmd);

    if (vendor_bh1750_wait_flag(I2C_FLAG_BTF, SET) == 0U) {
        return PLATFORM_BUSY;
    }
    I2C_GenerateSTOP(VENDOR_BH1750_I2C, ENABLE);
    return PLATFORM_OK;
}

/**
 * @brief 从 BH1750 读取 2 字节测量结果（大端）。
 */
static platform_status_t vendor_bh1750_read_bytes(uint8_t *hi, uint8_t *lo)
{
    if (vendor_bh1750_wait_flag(I2C_FLAG_BUSY, RESET) == 0U) {
        return PLATFORM_BUSY;
    }

    I2C_GenerateSTART(VENDOR_BH1750_I2C, ENABLE);
    if (vendor_bh1750_wait_flag(I2C_FLAG_SB, SET) == 0U) {
        return PLATFORM_BUSY;
    }

    I2C_Send7bitAddress(VENDOR_BH1750_I2C, VENDOR_BH1750_ADDR_READ,
                        I2C_Direction_Receiver);
    if (vendor_bh1750_wait_addr() == 0U) {
        return PLATFORM_BUSY;
    }
    (void)I2C_ReadRegister(VENDOR_BH1750_I2C, I2C_Register_SR1);
    (void)I2C_ReadRegister(VENDOR_BH1750_I2C, I2C_Register_SR2);

    /*
     * 2 字节读取：第一字节保持 ACK，收到第一字节后关闭 ACK 并 STOP，
     * 第二字节以 NACK 结束（STM32F4 标准 2 字节接收时序）。
     */
    if (vendor_bh1750_wait_flag(I2C_FLAG_RXNE, SET) == 0U) {
        return PLATFORM_BUSY;
    }
    *hi = (uint8_t)I2C_ReceiveData(VENDOR_BH1750_I2C);

    I2C_AcknowledgeConfig(VENDOR_BH1750_I2C, DISABLE);
    I2C_GenerateSTOP(VENDOR_BH1750_I2C, ENABLE);
    if (vendor_bh1750_wait_flag(I2C_FLAG_RXNE, SET) == 0U) {
        I2C_AcknowledgeConfig(VENDOR_BH1750_I2C, ENABLE);
        return PLATFORM_BUSY;
    }
    *lo = (uint8_t)I2C_ReceiveData(VENDOR_BH1750_I2C);
    I2C_AcknowledgeConfig(VENDOR_BH1750_I2C, ENABLE);
    return PLATFORM_OK;
}

/**
 * @brief 初始化 I2C1 和 BH1750 连续高分辨率测量模式。
 */
platform_status_t vendor_stm32_bh1750_init(void)
{
    platform_status_t status;

    vendor_bh1750_i2c_init();

    status = vendor_bh1750_write_cmd(VENDOR_BH1750_CMD_POWER_ON);
    if (status != PLATFORM_OK) {
        vendor_bh1750_i2c_recover();
        return status;
    }

    status = vendor_bh1750_write_cmd(VENDOR_BH1750_CMD_CONT_H_RES);
    if (status != PLATFORM_OK) {
        vendor_bh1750_i2c_recover();
        return status;
    }

    return PLATFORM_OK;
}

/**
 * @brief 读取 BH1750 原始 16 位光照值。
 */
platform_status_t vendor_stm32_bh1750_read_raw(uint16_t *raw)
{
    platform_status_t status;
    uint8_t hi = 0U;
    uint8_t lo = 0U;

    if (raw == 0) {
        return PLATFORM_INVALID_PARAM;
    }

    status = vendor_bh1750_read_bytes(&hi, &lo);
    if (status != PLATFORM_OK) {
        vendor_bh1750_i2c_recover();
        return status;
    }

    *raw = (uint16_t)(((uint16_t)hi << 8) | (uint16_t)lo);
    return PLATFORM_OK;
}
