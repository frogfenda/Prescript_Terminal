/*
【模块职责】板级总入口。收束独占总线、无需SYS协调的外设初始化，并为setup/休眠流程预留统一入口。
【阅读提示】当前只接管外挂SPI NAND；共享I2C传感器和已有HAL外设仍保持原初始化所有权。
*/
#pragma once
#include <Arduino.h>

namespace BSP::Board
{
    // 【函数说明】最早期板级入口。适合放置不依赖 SYS/HAL 的无状态硬件准备动作。
    void BeginEarly();

    // 【函数说明】常规板级入口。初始化外挂NAND并输出诊断；失败不阻止内部文件系统和APP启动。
    void Begin();

    // 【函数说明】统一初始化共享 Wire1 总线并配置 ESP32-S3 硬件 I2C 超时（约 6.55ms）。
    void EnsureWire1();

    // 【函数说明】共享 Wire1 确定性有界探测/读写接口（Core 1 主循环唯一写者）。
    // 规避 ESP-IDF 4.4 / Arduino-ESP32 2.0.14 的三项已知 I2C 缺陷：
    // 1) I2C_LL_MASTER_RX_INT 漏设 NACK 中断，导致合并读遇到 NACK 时丢失中断；
    // 2) i2c_master_cmd_begin() 用 max(timeout, 1000ms) 等队列，导致单次异常卡死主循环 1 秒；
    // 3) i2c_hw_fsm_reset() 复位外设后漏恢复 time_out_en=1。
    // 本组接口保持标准 I2C 100kHz 与 Repeated-START 波形，NACK 约 0.1ms 返回，异常最坏 <=8ms。
    bool Wire1Probe(uint8_t address);
    bool Wire1WriteRegs(uint8_t address, uint8_t reg, const uint8_t *data, size_t len);
    bool Wire1ReadRegs(uint8_t address, uint8_t reg, uint8_t *data, size_t len);
}
