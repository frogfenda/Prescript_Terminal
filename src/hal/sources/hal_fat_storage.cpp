/*
【模块职责】将外挂 W25Q64/W25Q128 NOR 的同一套 ESP-IDF 磨损均衡逻辑块提供给 FatFs/VFS 或 USB MSC。
【所有权】ESP 文件系统与 USB 块设备互斥；切换前卸载原所有者。
【初始化】wl_mount 创建/恢复磨损均衡元数据；FAT 挂载失败绝不自动格式化。
*/
#include "hal/hal_fat_storage.h"
#include "bsp/bsp_flash_w25q128.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <esp_heap_caps.h>
#include <wear_levelling.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "diskio_impl.h"
#include "diskio_wl.h"
#include "esp_vfs_fat.h"
#include "vfs_api.h"

namespace
{
    class NorFatFs final : public fs::FS
    {
    public:
        NorFatFs() : fs::FS(fs::FSImplPtr(new VFSImpl())) {}
        void Attach(const char *mountPoint) { _impl->mountpoint(mountPoint); }
        void Detach() { _impl->mountpoint(nullptr); }
    };

    HAL::FatStorage::Owner s_owner = HAL::FatStorage::Owner::None;
    HAL::FatStorage::Geometry s_geometry;
    NorFatFs s_fileSystem;
    wl_handle_t s_wl = WL_INVALID_HANDLE;
    BYTE s_drive = FF_DRV_NOT_USED;
    char s_drivePath[4] = {};
    char s_mountPath[16] = {};
    FATFS *s_fatfs = nullptr;
    bool s_vfsRegistered = false;
    uint8_t *s_sectorCache = nullptr;

    SemaphoreHandle_t s_mutex = nullptr;

    // USB回调运行在TinyUSB任务；卸载时必须等正在进行的块读写结束。
    class BlockLock
    {
    public:
        BlockLock()
        {
            if (!s_mutex)
                s_mutex = xSemaphoreCreateMutex();
            locked_ = s_mutex && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE;
        }
        ~BlockLock() { if (locked_) xSemaphoreGive(s_mutex); }
        explicit operator bool() const { return locked_; }
    private:
        bool locked_ = false;
    };

    bool beginBlocks()
    {
        if (s_wl != WL_INVALID_HANDLE)
            return true;
        if (!BSP::W25q128::Begin())
        {
            BSP::W25q128::PrintDiagnostics();
            return false;
        }
        const esp_err_t error = wl_mount(BSP::W25q128::Partition(), &s_wl);
        if (error != ESP_OK)
        {
            s_wl = WL_INVALID_HANDLE;
            Serial.printf("[FATFS] 外挂NOR磨损均衡初始化失败：%s。\n", esp_err_to_name(error));
            return false;
        }
        const size_t sectorSize = wl_sector_size(s_wl);
        const size_t bytes = wl_size(s_wl);
        if (sectorSize == 0 || sectorSize > UINT16_MAX || bytes == 0 || bytes % sectorSize != 0)
        {
            wl_unmount(s_wl);
            s_wl = WL_INVALID_HANDLE;
            return false;
        }
        s_geometry.usableBytes = bytes;
        s_geometry.blockSize = static_cast<uint16_t>(sectorSize);
        s_geometry.blockCount = bytes / sectorSize;
        return true;
    }

    bool endBlocks()
    {
        if (s_wl != WL_INVALID_HANDLE)
        {
            const esp_err_t error = wl_unmount(s_wl);
            if (error != ESP_OK)
            {
                Serial.printf("[FATFS] 外挂NOR磨损均衡卸载失败：%s。\n", esp_err_to_name(error));
                return false;
            }
            s_wl = WL_INVALID_HANDLE;
        }
        s_geometry = HAL::FatStorage::Geometry{};
        return true;
    }

    void unregisterVolume()
    {
        if (s_fatfs)
            (void)f_mount(nullptr, s_drivePath, 0);
        s_fileSystem.Detach();
        if (s_vfsRegistered)
            (void)esp_vfs_fat_unregister_path(s_mountPath);
        if (s_drive != FF_DRV_NOT_USED)
        {
            ff_diskio_clear_pdrv_wl(s_wl);
            ff_diskio_unregister(s_drive);
        }
        s_drive = FF_DRV_NOT_USED;
        s_drivePath[0] = '\0';
        s_mountPath[0] = '\0';
        s_fatfs = nullptr;
        s_vfsRegistered = false;
    }

    bool registerVolume(const char *mountPoint, uint8_t maxOpenFiles)
    {
        if (strlen(mountPoint) >= sizeof(s_mountPath) || mountPoint[0] != '/')
            return false;
        if (ff_diskio_get_drive(&s_drive) != ESP_OK || s_drive == FF_DRV_NOT_USED || s_drive > 9)
            return false;
        snprintf(s_drivePath, sizeof(s_drivePath), "%u:", static_cast<unsigned int>(s_drive));
        strlcpy(s_mountPath, mountPoint, sizeof(s_mountPath));
        esp_err_t error = ff_diskio_register_wl_partition(s_drive, s_wl);
        if (error != ESP_OK)
            return false;
        error = esp_vfs_fat_register(s_mountPath, s_drivePath, maxOpenFiles, &s_fatfs);
        if (error != ESP_OK)
            return false;
        s_vfsRegistered = true;
        const FRESULT result = f_mount(s_fatfs, s_drivePath, 1);
        if (result != FR_OK)
        {
            Serial.printf("[FATFS] 外挂NOR FAT挂载失败：FRESULT=%u；未格式化，请进入USB磁盘模式建立FAT卷并复制资源。\n",
                          static_cast<unsigned int>(result));
            return false;
        }
        s_fileSystem.Attach(s_mountPath);
        return true;
    }

    bool usbRangeIsValid(uint64_t address, uint32_t size)
    {
        return s_owner == HAL::FatStorage::Owner::UsbMassStorage &&
               s_wl != WL_INVALID_HANDLE && size <= INT32_MAX &&
               size <= s_geometry.usableBytes && address <= s_geometry.usableBytes - size;
    }
}

namespace HAL::FatStorage
{
    bool MountForEsp(const char *mountPoint, uint8_t maxOpenFiles)
    {
        BlockLock lock;
        if (!lock) return false;
        if (s_owner == Owner::EspFileSystem)
            return s_vfsRegistered;
        if (s_owner != Owner::None || !mountPoint || mountPoint[0] == '\0' || !beginBlocks())
            return false;
        if (!registerVolume(mountPoint, maxOpenFiles))
        {
            unregisterVolume();
            (void)endBlocks();
            return false;
        }
        s_owner = Owner::EspFileSystem;
        Serial.printf("[FATFS] 外挂NOR已挂载：路径=%s，容量=%luKiB，扇区=%u字节。\n",
                      mountPoint, static_cast<unsigned long>(s_geometry.usableBytes / 1024),
                      s_geometry.blockSize);
        return true;
    }

    void UnmountFromEsp()
    {
        BlockLock lock;
        if (!lock) return;
        if (s_owner != Owner::EspFileSystem)
            return;
        unregisterVolume();
        if (endBlocks())
            s_owner = Owner::None;
    }

    bool OpenForUsb()
    {
        BlockLock lock;
        if (!lock) return false;
        if (s_owner == Owner::UsbMassStorage)
            return true;
        if (s_owner != Owner::None || !beginBlocks())
            return false;
        s_sectorCache = static_cast<uint8_t *>(heap_caps_malloc(
            s_geometry.blockSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (!s_sectorCache)
        {
            (void)endBlocks();
            return false;
        }
        // 不要求已有FAT：新芯片可在PC侧显式格式化；普通应用挂载从不调用f_mkfs。
        s_owner = Owner::UsbMassStorage;
        return true;
    }

    void CloseForUsb()
    {
        BlockLock lock;
        if (!lock) return;
        if (s_owner != Owner::UsbMassStorage || !endBlocks())
            return;
        heap_caps_free(s_sectorCache);
        s_sectorCache = nullptr;
        s_owner = Owner::None;
    }

    int32_t Read(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufferSize)
    {
        BlockLock lock;
        if (!lock) return -1;
        const uint64_t address = static_cast<uint64_t>(lba) * s_geometry.blockSize + offset;
        if (!buffer || !usbRangeIsValid(address, bufferSize))
            return -1;
        return wl_read(s_wl, static_cast<size_t>(address), buffer, bufferSize) == ESP_OK
                   ? static_cast<int32_t>(bufferSize) : -1;
    }

    int32_t Write(uint32_t lba, uint32_t offset, const uint8_t *buffer, uint32_t bufferSize)
    {
        BlockLock lock;
        if (!lock) return -1;
        uint64_t address = static_cast<uint64_t>(lba) * s_geometry.blockSize + offset;
        if (!buffer || !s_sectorCache || !usbRangeIsValid(address, bufferSize))
            return -1;
        uint32_t remaining = bufferSize;
        while (remaining > 0)
        {
            const size_t sectorStart = static_cast<size_t>(address / s_geometry.blockSize) * s_geometry.blockSize;
            const size_t inSector = address % s_geometry.blockSize;
            const size_t chunk = std::min<size_t>(remaining, s_geometry.blockSize - inSector);
            const uint8_t *sectorData = buffer;
            if (inSector != 0 || chunk != s_geometry.blockSize)
            {
                if (wl_read(s_wl, sectorStart, s_sectorCache, s_geometry.blockSize) != ESP_OK)
                    return -1;
                memcpy(s_sectorCache + inSector, buffer, chunk);
                sectorData = s_sectorCache;
            }
            if (wl_erase_range(s_wl, sectorStart, s_geometry.blockSize) != ESP_OK ||
                wl_write(s_wl, sectorStart, sectorData, s_geometry.blockSize) != ESP_OK)
                return -1;
            address += chunk;
            buffer += chunk;
            remaining -= chunk;
        }
        return static_cast<int32_t>(bufferSize);
    }

    Owner CurrentOwner() { return s_owner; }
    bool IsMountedForEsp() { return s_owner == Owner::EspFileSystem && s_vfsRegistered; }
    bool IsOpenForUsb() { return s_owner == Owner::UsbMassStorage; }
    Geometry GetGeometry() { return s_geometry; }
    fs::FS &FileSystem() { return s_fileSystem; }
}
