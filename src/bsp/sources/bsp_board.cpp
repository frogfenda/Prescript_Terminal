/*
【模块职责】板级总入口实现。收束不依赖SYS/HAL的独立外设初始化；共享总线传感器仍由各SYS拥有。
*/
#include "bsp/bsp_board.h"
#include "bsp/bsp_flash_w25q128.h"
#include "bsp/bsp_pins.h"
#include <driver/gpio.h>

// Run during global construction, before Arduino/NVS/USB initialization.
__attribute__((constructor(101))) static void HoldBootBacklightOff()
{
    BSP::Board::BeginEarly();
}

// Arduino invokes this hook before creating the setup/loop task and starting USB.
extern "C" void initVariant()
{
    BSP::Board::BeginEarly();
}

namespace BSP::Board
{
    // 先预置低电平，再使能输出，保持屏幕初始化完成前背光关闭。
    void BeginEarly()
    {
        gpio_set_level(static_cast<gpio_num_t>(Pins::LCD_BLK), 0);
        gpio_set_level(static_cast<gpio_num_t>(Pins::AUDIO_AMP_CTRL), 0);
        gpio_config_t config = {};
        config.pin_bit_mask = (1ULL << Pins::LCD_BLK) | (1ULL << Pins::AUDIO_AMP_CTRL);
        config.mode = GPIO_MODE_OUTPUT;
        config.pull_up_en = GPIO_PULLUP_DISABLE;
        config.pull_down_en = GPIO_PULLDOWN_ENABLE;
        config.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&config);
        gpio_hold_dis(static_cast<gpio_num_t>(Pins::LCD_BLK));
        gpio_hold_dis(static_cast<gpio_num_t>(Pins::AUDIO_AMP_CTRL));
        // Keep later GPIO initialization from briefly releasing the backlight.
        // The display driver releases this only after a black scan has settled.
        gpio_hold_en(static_cast<gpio_num_t>(Pins::LCD_BLK));
        gpio_hold_en(static_cast<gpio_num_t>(Pins::AUDIO_AMP_CTRL));
    }

    // 初始化独占SPI3的外挂NOR；失败不阻止内部文件系统和APP启动。
    void Begin()
    {
        (void)BSP::W25q128::Begin();
        BSP::W25q128::PrintDiagnostics();
    }
}

