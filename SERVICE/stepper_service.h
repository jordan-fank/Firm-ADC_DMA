/**
 * @file stepper_service.h
 * @brief 步进电机 USART1 指令服务（SP 协议）。
 *
 * 分层位置：APP -> SERVICE(本文件) -> PLATFORM -> IMPLEMENT -> VENDOR。
 *
 * 协议（ASCII，行结束 CRLF）：
 *   上位机 -> MCU：
 *     SP MOVE <pulses> <freq_hz> <accel_hz_s>
 *     SP STOP
 *     SP POS
 *     SP ZERO
 *     SP PING
 *   MCU -> 上位机：
 *     SP OK MOVE / SP OK STOP / SP PONG
 *     SP ERR <code>
 *     SP ST st=<0|1|2|3> pos=<signed> rem=<signed> f=<hz>
 *
 * 说明：SP 行与原有 D/RPM 遥测行共用 USART1，但不进入 ADC 数据流。
 */

#ifndef STEPPER_SERVICE_H
#define STEPPER_SERVICE_H

/**
 * @brief 初始化步进电机服务（绑定板级对象并初始化驱动）。
 */
void stepper_service_init(void);

/**
 * @brief 主循环轮询：读取 USART1 命令行并推送状态变化。
 */
void stepper_service_poll(void);

#endif /* STEPPER_SERVICE_H */
