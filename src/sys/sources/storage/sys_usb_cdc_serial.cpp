#include "sys/storage/sys_usb_cdc_serial.h"

#include <algorithm>
#include <esp_heap_caps.h>

BufferedUSBCDC CDCSerial(0);

BufferedUSBCDC::BufferedUSBCDC(uint8_t interfaceNumber)
    : USBCDC(interfaceNumber)
{
}

bool BufferedUSBCDC::ensureLock()
{
    if (bufferLock_)
        return true;

    bufferLock_ = xSemaphoreCreateMutex();
    return bufferLock_ != nullptr;
}

void BufferedUSBCDC::ensureTxBufferLocked()
{
    if (txBuffer_ && txCapacity_ == TX_BUFFER_SIZE)
        return;

    uint8_t *psram = static_cast<uint8_t *>(
        heap_caps_malloc(TX_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (psram)
    {
        // 若此前已暂存少量早期日志于内部兜底缓冲，先无损搬迁到 PSRAM 环。
        const size_t existing = txCount_;
        if (txBuffer_ && existing > 0)
        {
            const size_t first = std::min(existing, txCapacity_ - txTail_);
            memcpy(psram, txBuffer_ + txTail_, first);
            if (existing > first)
                memcpy(psram + first, txBuffer_, existing - first);
            txTail_ = 0;
            txHead_ = existing % TX_BUFFER_SIZE;
        }
        txBuffer_ = psram;
        txCapacity_ = TX_BUFFER_SIZE;
        return;
    }

    if (!txBuffer_)
    {
        txBuffer_ = fallbackTxBuffer_;
        txCapacity_ = FALLBACK_TX_BUFFER_SIZE;
    }
}

bool BufferedUSBCDC::Configure(size_t rxBufferSize, uint32_t txTimeoutMs)
{
    if (!ensureLock())
        return false;

    if (xSemaphoreTake(bufferLock_, portMAX_DELAY) == pdTRUE)
    {
        ensureTxBufferLocked();
        xSemaphoreGive(bufferLock_);
    }

    setTxTimeoutMs(txTimeoutMs);
    return setRxBufferSize(rxBufferSize) == rxBufferSize;
}

void BufferedUSBCDC::bufferLocked(const uint8_t *buffer, size_t size)
{
    ensureTxBufferLocked();
    if (!txBuffer_ || txCapacity_ == 0)
        return;

    for (size_t i = 0; i < size; ++i)
    {
        if (txCount_ == txCapacity_)
        {
            txTail_ = (txTail_ + 1) % txCapacity_;
            --txCount_;
            ++droppedBytes_;
        }

        txBuffer_[txHead_] = buffer[i];
        txHead_ = (txHead_ + 1) % txCapacity_;
        ++txCount_;
    }
}

void BufferedUSBCDC::flushBufferedLocked()
{
    if (!txBuffer_ || txCapacity_ == 0)
        return;

    while (txCount_ > 0)
    {
        /*
         * Arduino-ESP32 2.0.14的availableForWrite()以主机DTR作为“串口已打开”条件。
         * 这里必须尊重该条件：主机关闭时日志只留在本类环形缓冲，不能继续向TinyUSB FIFO
         * 投递，否则无人读取的FIFO会填满，并可能影响下一次COM端口重连。PlatformIO、pyserial
         * 和常用串口工具都会在真正打开端口时置DTR，届时再统一补发积压日志。
         */
        const int available = USBCDC::availableForWrite();
        if (available <= 0)
            break;

        const size_t contiguous = std::min(txCount_, txCapacity_ - txTail_);
        const size_t chunk = std::min(contiguous, static_cast<size_t>(available));
        const size_t sent = USBCDC::write(txBuffer_ + txTail_, chunk);
        if (sent == 0)
            break;

        txTail_ = (txTail_ + sent) % txCapacity_;
        txCount_ -= sent;
    }
}

size_t BufferedUSBCDC::write(uint8_t value)
{
    return write(&value, 1);
}

size_t BufferedUSBCDC::write(const uint8_t *buffer, size_t size)
{
    // 日志不应在 ISR 中等待互斥锁；遇到这种误用时直接拒绝本次写入。
    if (xPortInIsrContext())
        return 0;

    if (!buffer || size == 0 || !ensureLock())
        return 0;

    if (xSemaphoreTake(bufferLock_, portMAX_DELAY) != pdTRUE)
        return 0;

    flushBufferedLocked();

    // 所有日志先进入统一环形缓冲，再尽可能非阻塞地送往 CDC。
    bufferLocked(buffer, size);
    flushBufferedLocked();

    xSemaphoreGive(bufferLock_);
    return size;
}

bool BufferedUSBCDC::writePacketIfSpace(const uint8_t *prefix, size_t prefixLen, const uint8_t *data, size_t dataLen)
{
    if (xPortInIsrContext())
        return false;

    const size_t total = prefixLen + dataLen;
    if (total == 0)
        return true;
    if (!ensureLock())
        return false;

    if (xSemaphoreTake(bufferLock_, portMAX_DELAY) != pdTRUE)
        return false;

    ensureTxBufferLocked();
    if (total > txCapacity_)
    {
        xSemaphoreGive(bufferLock_);
        return false;
    }

    flushBufferedLocked();
    if (txCapacity_ - txCount_ < total)
    {
        xSemaphoreGive(bufferLock_);
        return false;
    }

    if (prefix && prefixLen > 0)
        bufferLocked(prefix, prefixLen);
    if (data && dataLen > 0)
        bufferLocked(data, dataLen);
    flushBufferedLocked();

    xSemaphoreGive(bufferLock_);
    return true;
}

void BufferedUSBCDC::flush()
{
    if (!ensureLock())
        return;

    if (xSemaphoreTake(bufferLock_, portMAX_DELAY) != pdTRUE)
        return;

    flushBufferedLocked();
    USBCDC::flush();

    xSemaphoreGive(bufferLock_);
}

void BufferedUSBCDC::Service()
{
    // 主循环无积压日志时直接返回，不每帧空转取锁或调用 USBCDC::flush()；
    // 有积压时仅做非阻塞尝试，避免 Core 0 正在写日志时把 Core 1 主循环卡在互斥锁上。
    if (!bufferLock_ || __atomic_load_n(&txCount_, __ATOMIC_RELAXED) == 0)
        return;

    if (xSemaphoreTake(bufferLock_, 0) != pdTRUE)
        return;

    flushBufferedLocked();
    xSemaphoreGive(bufferLock_);
}
