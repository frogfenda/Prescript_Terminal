#pragma once

#ifdef __cplusplus

#include <USBCDC.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/*
 * 手动注册的 TinyUSB CDC 串口。
 *
 * Arduino 自动 USB CDC 被关闭后，CDCSerial 接替全项目原有的 Serial 输出。
 * USB 主机尚未打开串口时，发送内容暂存在固定环形缓冲区中；主循环调用
 * Service() 后会在 CDC 可以发送时补发，避免丢失开机早期日志。
 */
class BufferedUSBCDC final : public USBCDC
{
public:
    // 8 KiB 环形缓冲优先放在 PSRAM，节省常驻内部 DRAM；PSRAM 不可用时自动退化到小容量内部兜底缓冲。
    static constexpr size_t TX_BUFFER_SIZE = 8192;
    static constexpr size_t FALLBACK_TX_BUFFER_SIZE = 512;

    explicit BufferedUSBCDC(uint8_t interfaceNumber = 0);

    bool Configure(size_t rxBufferSize, uint32_t txTimeoutMs);
    void Service();

    size_t write(uint8_t value) override;
    size_t write(const uint8_t *buffer, size_t size) override;
    /**
     * 【接口说明】协议回包专用的原子非阻塞写入：先尝试刷出积压字节，仅当环形缓冲剩余空间足以
     * 完整容纳 prefix + data 时才一次性入队并刷出，绝不覆写未发字节；空间不足时返回 false。
     */
    bool writePacketIfSpace(const uint8_t *prefix, size_t prefixLen, const uint8_t *data, size_t dataLen);
    void flush() override;

private:
    bool ensureLock();
    void ensureTxBufferLocked();
    void bufferLocked(const uint8_t *buffer, size_t size);
    void flushBufferedLocked();

    SemaphoreHandle_t bufferLock_ = nullptr;
    uint8_t *txBuffer_ = nullptr;
    size_t txCapacity_ = 0;
    uint8_t fallbackTxBuffer_[FALLBACK_TX_BUFFER_SIZE] = {};
    size_t txHead_ = 0;
    size_t txTail_ = 0;
    size_t txCount_ = 0;
    size_t droppedBytes_ = 0;
};

// 使用 -DNO_GLOBAL_SERIAL 禁用 Arduino 的 HardwareSerial Serial 后由 CDC 接管日志。
extern BufferedUSBCDC CDCSerial;

// 兼容原有调用点以及第三方头文件中的默认 Stream 参数；所有 Serial 均落到 CDCSerial。
#ifndef Serial
#define Serial CDCSerial
#endif

#endif // __cplusplus
