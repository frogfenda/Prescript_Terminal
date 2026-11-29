#include "bsp/bsp_flash_w25q128.h"
#include "bsp/bsp_pins.h"

#include <driver/spi_master.h>
#include <esp_flash.h>
#include <esp_flash_spi_init.h>

namespace
{
    esp_flash_t *s_chip = nullptr;
    const esp_partition_t *s_partition = nullptr;
    bool s_busOwned = false;
    uint32_t s_jedecId = 0;
    uint32_t s_size = 0;
    esp_err_t s_error = ESP_OK;

    const char *chipModel()
    {
        const uint32_t memoryType = (s_jedecId >> 8) & 0xFF;
        if ((s_jedecId >> 16) == 0xEF && (memoryType == 0x40 || memoryType == 0x60))
        {
            if ((s_jedecId & 0xFF) == 0x17) return "W25Q64";
            if ((s_jedecId & 0xFF) == 0x18) return "W25Q128";
        }
        return "SPI NOR";
    }

    bool fail(esp_err_t error)
    {
        s_error = error;
        if (s_chip)
        {
            spi_bus_remove_flash_device(s_chip);
            s_chip = nullptr;
        }
        if (s_busOwned)
        {
            spi_bus_free(SPI3_HOST);
            s_busOwned = false;
        }
        return false;
    }
}

namespace BSP::W25q128
{
    bool Begin()
    {
        if (s_partition)
            return true;

        s_jedecId = 0;
        s_size = 0;
        spi_bus_config_t bus = {};
        bus.mosi_io_num = Pins::FLASH_MOSI;
        bus.miso_io_num = Pins::FLASH_MISO;
        bus.sclk_io_num = Pins::FLASH_SCLK;
        bus.quadwp_io_num = -1;
        bus.quadhd_io_num = -1;
        bus.data4_io_num = -1;
        bus.data5_io_num = -1;
        bus.data6_io_num = -1;
        bus.data7_io_num = -1;
        bus.max_transfer_sz = 4096;
        bus.flags = SPICOMMON_BUSFLAG_MASTER;
        esp_err_t error = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);
        if (error != ESP_OK)
            return fail(error);
        s_busOwned = true;

        // 只连接 CLK/DI/DO/CS，使用单线读取，不要求 WP#/HOLD# 接入 GPIO。
        esp_flash_spi_device_config_t device = {};
        device.host_id = SPI3_HOST;
        device.cs_io_num = Pins::FLASH_CS;
        device.io_mode = SPI_FLASH_SLOWRD;
        device.speed = ESP_FLASH_20MHZ;
        error = spi_bus_add_flash_device(&s_chip, &device);
        if (error != ESP_OK)
            return fail(error);
        error = esp_flash_init(s_chip);
        if (error != ESP_OK)
            return fail(error);
        error = esp_flash_read_id(s_chip, &s_jedecId);
        if (error != ESP_OK)
            return fail(error);
        error = esp_flash_get_size(s_chip, &s_size);
        if (error != ESP_OK)
            return fail(error);

        // W25Q64/W25Q128 分别为 8/16MiB；同时核对 NOR 系列、容量码和驱动探测值。
        // EF6017 是 8MiB W25Q64，不能按 16MiB 注册；只接受匹配的 NOR 系列。
        const uint32_t memoryType = (s_jedecId >> 8) & 0xFF;
        const uint32_t capacityId = s_jedecId & 0xFF;
        const bool capacityMatches =
            (capacityId == 0x17 && s_size == 8UL * 1024UL * 1024UL) ||
            (capacityId == 0x18 && s_size == 16UL * 1024UL * 1024UL);
        if ((s_jedecId >> 16) != 0xEF || (memoryType != 0x40 && memoryType != 0x60) ||
            !capacityMatches)
            return fail(ESP_ERR_NOT_SUPPORTED);

        error = esp_partition_register_external(s_chip, 0, s_size, "ext_nor",
                                                ESP_PARTITION_TYPE_DATA,
                                                ESP_PARTITION_SUBTYPE_DATA_FAT,
                                                &s_partition);
        if (error != ESP_OK)
            return fail(error);
        s_error = ESP_OK;
        return true;
    }

    const esp_partition_t *Partition()
    {
        return s_partition;
    }

    void PrintDiagnostics()
    {
        Serial.printf("[BSP][外挂Flash] %s %s：JEDEC=%06lX，容量=%luKiB，SPI3=20MHz，CS=%d CLK=%d MISO=%d MOSI=%d，错误=%s。\n",
                      chipModel(),
                      s_partition ? "初始化成功" : "初始化失败",
                      static_cast<unsigned long>(s_jedecId),
                      static_cast<unsigned long>(s_size / 1024),
                      Pins::FLASH_CS, Pins::FLASH_SCLK, Pins::FLASH_MISO, Pins::FLASH_MOSI,
                      esp_err_to_name(s_error));
    }
}
