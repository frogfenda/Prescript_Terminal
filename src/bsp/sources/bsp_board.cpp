/*
【模块职责】板级总入口实现。收束不依赖SYS/HAL的独立外设初始化；共享总线传感器仍由各SYS拥有。
*/
#include "bsp/bsp_board.h"
#include "bsp/bsp_flash_w25n01.h"
#include "bsp/bsp_pins.h"
#include <Wire.h>
#include <driver/gpio.h>
#include <driver/i2c.h>
#include <soc/i2c_struct.h>

namespace BSP::Board
{
    namespace
    {
        bool s_wire1_initialized = false;
        // ESP32-S3 I2C 核心时钟为 40MHz XTAL，timeout=18 表示 2^18/40MHz ≈ 6.55ms。
        constexpr uint32_t WIRE1_HW_TIMEOUT_EXP = 18;
        constexpr uint32_t WIRE1_POLL_TIMEOUT_US = 8000;
        constexpr uint32_t WIRE1_ALL_INT_MASK = 0x3FFFFU;
        constexpr size_t WIRE1_HW_FIFO_BYTES = 32;

        // ESP32-S3 I2C 硬件命令操作码（对齐 hal/esp32s3/include/hal/i2c_ll.h）。
        constexpr uint32_t I2C_OP_WRITE = 1U;
        constexpr uint32_t I2C_OP_STOP = 2U;
        constexpr uint32_t I2C_OP_READ = 3U;
        constexpr uint32_t I2C_OP_RESTART = 6U;

        constexpr uint32_t EncodeI2cCmd(uint32_t opCode,
                                        uint8_t byteNum = 0,
                                        bool ackCheckEn = false,
                                        bool ackVal = false)
        {
            return static_cast<uint32_t>(byteNum) |
                   (ackCheckEn ? (1U << 8) : 0U) |
                   (ackVal ? (1U << 10) : 0U) |
                   ((opCode & 0x7U) << 11);
        }

        void ApplyWire1HardwareTimeout()
        {
            if (I2C1.to.time_out_en == 0 || I2C1.to.time_out_value != WIRE1_HW_TIMEOUT_EXP)
            {
                I2C1.to.time_out_value = WIRE1_HW_TIMEOUT_EXP;
                I2C1.to.time_out_en = 1;
                I2C1.ctr.conf_upgate = 1;
            }
        }

        void ResetWire1Fifos()
        {
            I2C1.fifo_conf.nonfifo_en = 0;
            I2C1.fifo_conf.tx_fifo_rst = 1;
            I2C1.fifo_conf.tx_fifo_rst = 0;
            I2C1.fifo_conf.rx_fifo_rst = 1;
            I2C1.fifo_conf.rx_fifo_rst = 0;
        }

        void RecoverWire1Bus()
        {
            const gpio_num_t sdaPin = static_cast<gpio_num_t>(BSP::Pins::I2C_SDA);
            I2C1.int_clr.val = WIRE1_ALL_INT_MASK;
            I2C1.ctr.fsm_rst = 1;
            ResetWire1Fifos();

            if (I2C1.sr.bus_busy || gpio_get_level(sdaPin) == 0)
            {
                // 从机拉死 SDA 或控制器卡忙时，发 9 个 SCL 脉冲解锁并复位主状态机。
                I2C1.scl_sp_conf.scl_rst_slv_num = 9;
                I2C1.scl_sp_conf.scl_rst_slv_en = 0;
                I2C1.ctr.conf_upgate = 1;
                I2C1.scl_sp_conf.scl_rst_slv_en = 1;
                I2C1.ctr.conf_upgate = 1;
                delayMicroseconds(150);
                I2C1.ctr.fsm_rst = 1;
            }
            ApplyWire1HardwareTimeout();
        }

        bool PrepareWire1Bus()
        {
            if (!s_wire1_initialized)
                return false;

            ApplyWire1HardwareTimeout();

            const gpio_num_t sclPin = static_cast<gpio_num_t>(BSP::Pins::I2C_SCL);
            const gpio_num_t sdaPin = static_cast<gpio_num_t>(BSP::Pins::I2C_SDA);
            if (gpio_get_level(sclPin) == 0)
                return false;

            if (I2C1.sr.bus_busy || gpio_get_level(sdaPin) == 0)
            {
                RecoverWire1Bus();
                if (gpio_get_level(sclPin) == 0 || gpio_get_level(sdaPin) == 0 || I2C1.sr.bus_busy)
                    return false;
            }
            return true;
        }

        bool ExecuteWire1Polled(const uint32_t *cmds, size_t cmdCount)
        {
            volatile uint32_t *hwCmds = &I2C1.comd0.val;
            for (size_t i = 0; i < cmdCount; ++i)
                hwCmds[i] = cmds[i];

            // 屏蔽 I2C1 中断，防止 ESP-IDF 驱动 ISR 介入本次轮询事务；Core 1 为 Wire1 唯一写者。
            I2C1.int_ena.val = 0;
            I2C1.int_clr.val = WIRE1_ALL_INT_MASK;
            I2C1.ctr.conf_upgate = 1;
            I2C1.ctr.trans_start = 1;

            const uint32_t startUs = micros();
            bool ok = false;
            for (;;)
            {
                i2c_int_raw_reg_t raw;
                raw.val = I2C1.int_raw.val;

                if (raw.nack_int_raw || raw.arbitration_lost_int_raw || raw.time_out_int_raw ||
                    raw.scl_st_to_int_raw || raw.scl_main_st_to_int_raw)
                {
                    ok = false;
                    break;
                }
                if (raw.trans_complete_int_raw)
                {
                    ok = true;
                    break;
                }
                if (static_cast<uint32_t>(micros() - startUs) >= WIRE1_POLL_TIMEOUT_US)
                {
                    ok = false;
                    break;
                }
            }

            if (!ok)
            {
                RecoverWire1Bus();
                return false;
            }

            I2C1.int_clr.val = WIRE1_ALL_INT_MASK;
            return true;
        }
    }

    // 【函数说明】板级最早期入口。当前保持空实现，用来保留未来统一初始化顺序的位置。
    void BeginEarly()
    {
        // 当前 WiFi 关闭、串口初始化等仍由 main.cpp 控制，避免改变开机时序。
    }

    // 【函数说明】板级常规入口。初始化独占SPI3的外挂NAND；失败不阻止内部文件系统和APP启动。
    void Begin()
    {
        (void)BSP::W25n01::Begin();
        BSP::W25n01::PrintDiagnostics();
    }

    void EnsureWire1()
    {
        if (!s_wire1_initialized)
        {
            Wire1.begin(BSP::Pins::I2C_SDA, BSP::Pins::I2C_SCL);
            Wire1.setClock(100000);
            Wire1.setTimeOut(15);
            s_wire1_initialized = true;
        }
        (void)i2c_set_timeout(I2C_NUM_1, static_cast<int>(WIRE1_HW_TIMEOUT_EXP));
        ApplyWire1HardwareTimeout();
    }

    bool Wire1Probe(uint8_t address)
    {
        if (address == 0 || !PrepareWire1Bus())
            return false;

        ResetWire1Fifos();
        I2C1.data.val = static_cast<uint32_t>((address << 1) | 0U);

        const uint32_t cmds[3] = {
            EncodeI2cCmd(I2C_OP_RESTART),
            EncodeI2cCmd(I2C_OP_WRITE, 1, true, false),
            EncodeI2cCmd(I2C_OP_STOP),
        };
        return ExecuteWire1Polled(cmds, 3);
    }

    bool Wire1WriteRegs(uint8_t address, uint8_t reg, const uint8_t *data, size_t len)
    {
        if (address == 0 || !data || len == 0 || (len + 2) > WIRE1_HW_FIFO_BYTES)
            return false;
        if (!PrepareWire1Bus())
            return false;

        ResetWire1Fifos();
        I2C1.data.val = static_cast<uint32_t>((address << 1) | 0U);
        I2C1.data.val = static_cast<uint32_t>(reg);
        for (size_t i = 0; i < len; ++i)
            I2C1.data.val = static_cast<uint32_t>(data[i]);

        const uint32_t cmds[3] = {
            EncodeI2cCmd(I2C_OP_RESTART),
            EncodeI2cCmd(I2C_OP_WRITE, static_cast<uint8_t>(len + 2), true, false),
            EncodeI2cCmd(I2C_OP_STOP),
        };
        return ExecuteWire1Polled(cmds, 3);
    }

    bool Wire1ReadRegs(uint8_t address, uint8_t reg, uint8_t *data, size_t len)
    {
        if (address == 0 || !data || len == 0 || len > WIRE1_HW_FIFO_BYTES)
            return false;
        if (!PrepareWire1Bus())
            return false;

        ResetWire1Fifos();
        I2C1.data.val = static_cast<uint32_t>((address << 1) | 0U);
        I2C1.data.val = static_cast<uint32_t>(reg);
        I2C1.data.val = static_cast<uint32_t>((address << 1) | 1U);

        uint32_t cmds[7] = {};
        size_t cmdCount = 0;
        cmds[cmdCount++] = EncodeI2cCmd(I2C_OP_RESTART);
        cmds[cmdCount++] = EncodeI2cCmd(I2C_OP_WRITE, 2, true, false);
        cmds[cmdCount++] = EncodeI2cCmd(I2C_OP_RESTART);
        cmds[cmdCount++] = EncodeI2cCmd(I2C_OP_WRITE, 1, true, false);
        if (len > 1)
            cmds[cmdCount++] = EncodeI2cCmd(I2C_OP_READ, static_cast<uint8_t>(len - 1), false, false);
        cmds[cmdCount++] = EncodeI2cCmd(I2C_OP_READ, 1, false, true);
        cmds[cmdCount++] = EncodeI2cCmd(I2C_OP_STOP);

        if (!ExecuteWire1Polled(cmds, cmdCount))
            return false;

        for (size_t i = 0; i < len; ++i)
            data[i] = static_cast<uint8_t>(I2C1.data.val & 0xFFU);
        return true;
    }
}

