/*
【模块职责】当前终端（“新新原理图主线”+“拓展版原理图”）唯一有效的板级引脚定义。
【验证状态】本文件只依据 2026-08-31 原理图建立，尚未经过实板电气、方向或时序验证。
【冲突约束】GPIO39/40/41/42 专用于 W25Q128，GPIO1 专用于 CHAG；不得再引入旧 PN532 SPI/RESET 用途。
*/
#pragma once
#include <Arduino.h>

namespace BSP::Pins
{
    // NV3007 QSPI 显示引脚。
    constexpr int LCD_CS = 10;
    constexpr int LCD_SCL = 12;
    constexpr int LCD_SDA0 = 11;
    constexpr int LCD_SDA1 = 13;
    constexpr int LCD_SDA2 = 14;
    constexpr int LCD_SDA3 = 9;
    constexpr int LCD_BLK = 45;
    constexpr int LCD_RST = 3;
    constexpr int LCD_TE = 46;

    constexpr int KNOB_A = 48;
    constexpr int KNOB_B = 47;
    constexpr int BTN_MAIN = 21;
    constexpr int BTN_SIDE = 15;

    // NS4168 使用标准 I2S；GPIO7 的 CTRL 低电平关断，高电平启用并选择右声道。
    constexpr int I2S_BCLK = 5;
    constexpr int I2S_LRC = 4;
    constexpr int I2S_DOUT = 6;
    constexpr int AUDIO_AMP_CTRL = 7;
    constexpr int BACKLIGHT = LCD_BLK;

    constexpr int BAT_ADC = 8;
    constexpr int CHRG = 1; // BQ24075 CHG#/CHAG，低电平表示正在充电。
    constexpr int BAT_DIVIDER_TOP_OHMS = 1000000;
    constexpr int BAT_DIVIDER_BOTTOM_OHMS = 1000000;

    constexpr int I2C_SDA = 18;
    constexpr int I2C_SCL = 17;
    // 扩展板 PCF8563 INT# 为开漏低有效；BSP 负责电平，HAL 将其与 ESP 定时器兜底一起登记为 Light Sleep 唤醒源。
    constexpr int RTC_INT = 2;

    /*
     * W25Q128使用独立SPI3；它是16MiB SPI NOR，由ESP-IDF驱动和磨损均衡层提供FAT块设备。
     * 原理图网络名把STG_MOSI/STG_MISO写反：GPIO39实际连到芯片DO/IO1，GPIO40实际连到DI/IO0。
     * 这里按芯片引脚的真实数据方向命名，不能再次按错误网络名交换。
     */
    constexpr int FLASH_CS = 42;
    constexpr int FLASH_SCLK = 41;
    constexpr int FLASH_MISO = 39;
    constexpr int FLASH_MOSI = 40;

    // PN532 HSU 使用 UART0（115200、8N1）：模组第37脚=GPIO43（TX），第36脚=GPIO44（RX）。
    // GPIO43 接 PN532 RX，GPIO44 接 PN532 TX；GPIO36/37 属于 R8 的 OPI PSRAM 总线。
    // PN532 模块需选择 HSU/UART 模式；不占用 Flash 的 SPI 引脚，也不使用旧 RESET 引脚。
    constexpr int NFC_UART_TX = 43;
    constexpr int NFC_UART_RX = 44;
}
