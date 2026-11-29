#pragma once

#include <Arduino.h>
#include <esp_partition.h>

// 外挂 W25Q64/W25Q128 SPI NOR：SPI3 独占，按探测容量注册分区，不擦除或格式化。
// 容量由 Partition()->size 提供。
namespace BSP::W25q128
{
    bool Begin();
    const esp_partition_t *Partition();
    void PrintDiagnostics();
}
