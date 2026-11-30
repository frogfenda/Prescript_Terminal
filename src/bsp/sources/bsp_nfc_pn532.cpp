/*
【模块职责】PN532 HSU 串口实体读写卡驱动。
【协议依据】NXP UM0701-02：普通帧、ACK、GetFirmwareVersion、SAMConfiguration、
RFConfiguration、InListPassiveTarget、InDataExchange 和 PowerDown。
https://www.nxp.com/docs/en/user-guide/141520.pdf
【并发】每条命令含 ACK/响应在同一互斥区完成；超时发送主机 ACK 终止未完成命令。
*/
#include "bsp/bsp_nfc_pn532.h"
#include "bsp/bsp_pins.h"
#include <HardwareSerial.h>
#include <cstring>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace
{
    HardwareSerial s_nfcUart(0);
    SemaphoreHandle_t s_mutex = nullptr;
    bool s_uartStarted = false;
    bool s_ready = false;
    uint8_t s_target = 0;
    uint8_t s_lastUserPage = 15;
    struct CommandStatus
    {
        uint8_t command = 0;
        bool ack = false;
        int16_t responseLength = -1;
        const char *failure = nullptr;
    } s_lastCommand;
    constexpr uint32_t kBaud = 115200;
    constexpr uint8_t kAck[] = {0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00};

    class BusLock
    {
    public:
        BusLock()
        {
            if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
            locked_ = s_mutex && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE;
        }
        ~BusLock() { if (locked_) xSemaphoreGive(s_mutex); }
        explicit operator bool() const { return locked_; }
    private:
        bool locked_ = false;
    };

    void clearRx()
    {
        while (s_nfcUart.available() > 0) (void)s_nfcUart.read();
    }

    void wakeUart()
    {
        if (!s_uartStarted)
        {
            pinMode(BSP::Pins::NFC_UART_RX, INPUT_PULLUP);
            s_nfcUart.setRxBufferSize(512);
            s_nfcUart.begin(kBaud, SERIAL_8N1, BSP::Pins::NFC_UART_RX, BSP::Pins::NFC_UART_TX);
            s_uartStarted = static_cast<bool>(s_nfcUart);
        }
        if (!s_uartStarted) return;
        const uint8_t wake[] = {0x55, 0x55, 0x00, 0x00, 0x00};
        s_nfcUart.write(wake, sizeof(wake));
        s_nfcUart.flush();
        vTaskDelay(pdMS_TO_TICKS(10)); // 先唤醒振荡器，再发送真正命令。
        clearRx();
    }

    void abortCommand()
    {
        s_nfcUart.write(kAck, sizeof(kAck));
        s_nfcUart.flush();
        vTaskDelay(pdMS_TO_TICKS(5));
        clearRx();
        s_target = 0;
    }

    bool readByte(uint8_t &value, uint32_t start, uint16_t timeoutMs)
    {
        while ((uint32_t)(millis() - start) < timeoutMs)
        {
            const int byte = s_nfcUart.read();
            if (byte >= 0)
            {
                value = static_cast<uint8_t>(byte);
                return true;
            }
            vTaskDelay(1);
        }
        return false;
    }

    // 返回含 TFI/响应码的长度；0 表示 ACK，-1 表示超时、NACK 或帧校验失败。
    int readFrame(uint8_t *data, size_t capacity, uint16_t timeoutMs)
    {
        const uint32_t start = millis();
        uint8_t value = 0;
        uint8_t zeros = 0;
        while (true)
        {
            if (!readByte(value, start, timeoutMs)) return -1;
            if (value == 0) { if (zeros < 2) ++zeros; }
            else if (value == 0xFF && zeros == 2) break;
            else zeros = 0;
        }
        uint8_t length = 0, lcs = 0;
        if (!readByte(length, start, timeoutMs) || !readByte(lcs, start, timeoutMs)) return -1;
        if (length == 0)
            return lcs == 0xFF && readByte(value, start, timeoutMs) && value == 0 ? 0 : -1;
        // 当前命令只需普通短帧；拒绝 NACK、扩展帧及损坏的长度字段。
        if (length == 0xFF || static_cast<uint8_t>(length + lcs) != 0) return -1;
        uint8_t sum = 0;
        for (uint16_t i = 0; i < length; ++i)
        {
            if (!readByte(value, start, timeoutMs)) return -1;
            sum += value;
            if (i < capacity) data[i] = value;
        }
        uint8_t dcs = 0, postamble = 0;
        if (!readByte(dcs, start, timeoutMs) || !readByte(postamble, start, timeoutMs) ||
            static_cast<uint8_t>(sum + dcs) != 0 || postamble != 0 || length > capacity) return -1;
        return length;
    }


    // response 含 D5 与命令响应码，调用方再验证业务数据长度/状态。
    int command(const uint8_t *cmd, size_t length, uint8_t *response, size_t capacity,
                uint16_t timeoutMs = 150, const char **failure = nullptr, bool wakePreamble = false)
    {
        s_lastCommand = {};
        s_lastCommand.command = cmd && length ? cmd[0] : 0;
        s_lastCommand.failure = "UART command invalid";
        if (failure) *failure = "UART command invalid";
        if (!s_uartStarted || !cmd || length == 0 || length > 24) return -1;
        clearRx();
        uint8_t frame[32] = {0x00, 0x00, 0xFF};
        frame[3] = static_cast<uint8_t>(length + 1);
        frame[4] = static_cast<uint8_t>(-frame[3]);
        frame[5] = 0xD4;
        uint8_t sum = 0xD4;
        for (size_t i = 0; i < length; ++i) { frame[6 + i] = cmd[i]; sum += cmd[i]; }
        frame[6 + length] = static_cast<uint8_t>(-sum);
        frame[7 + length] = 0x00;
        if (wakePreamble)
        {
            // UM0701-02 sections 6.3.2.1 and 7.2.11: >2 ms of dummy data before the frame.
            const uint8_t preamble[32] = {0x55, 0x55};
            s_nfcUart.write(preamble, sizeof(preamble));
        }
        s_nfcUart.write(frame, length + 8);
        s_nfcUart.flush();
        const int ack = readFrame(response, capacity, wakePreamble ? 1000 : 100);
        s_lastCommand.ack = ack == 0;
        s_lastCommand.failure = "UART ACK timeout/invalid/NACK";
        if (failure) *failure = "UART ACK timeout/invalid/NACK";
        if (ack == 0)
        {
            if (failure) *failure = "UART response timeout/invalid";
            const int count = readFrame(response, capacity, timeoutMs);
            s_lastCommand.responseLength = count;
            s_lastCommand.failure = "UART response timeout/invalid";
            if (count >= 2 && response[0] == 0xD5 && response[1] == static_cast<uint8_t>(cmd[0] + 1))
            {
                s_lastCommand.failure = nullptr;
                if (failure) *failure = nullptr;
                return count;
            }
            if (count >= 2)
            {
                s_lastCommand.failure = "UART unexpected response code";
                if (failure) *failure = s_lastCommand.failure;
            }
        }
        abortCommand();
        return -1;
    }

    bool firmwareVersion(uint8_t version[6])
    {
        const uint8_t cmd[] = {0x02};
        const int count = command(cmd, sizeof(cmd), version, 6);
        if (count < 0) return false;
        if (count != 6 || version[2] != 0x32)
        {
            s_lastCommand.failure = "GetFirmwareVersion length/chip ID mismatch";
            return false;
        }
        return true;
    }

    bool readCardData(uint8_t address, uint8_t data[16])
    {
        const uint8_t cmd[] = {0x40, s_target, 0x30, address};
        uint8_t response[19] = {};
        if (!s_ready || !s_target || !data ||
            command(cmd, sizeof(cmd), response, sizeof(response)) != 19 || response[2] != 0) return false;
        memcpy(data, response + 3, 16);
        return true;
    }
}

namespace BSP::NfcPn532
{
    bool IsReady() { BusLock lock; return lock && s_ready; }
    void MarkOffline() { BusLock lock; if (lock) { s_ready = false; s_target = 0; } }

    bool Begin(bool longBootWait) { return Reinitialize("开机初始化", longBootWait); }

    bool Reinitialize(const char *reason, bool longBootWait)
    {
        BusLock lock;
        if (!lock) return false;
        s_ready = false;
        s_target = 0;
        Serial.printf("[BSP][NFC] %s，初始化 PN532 HSU：UART0=%lu，TX=%d RX=%d。\n",
                      reason ? reason : "恢复请求", (unsigned long)kBaud,
                      BSP::Pins::NFC_UART_TX, BSP::Pins::NFC_UART_RX);
        wakeUart();
        if (longBootWait) vTaskDelay(pdMS_TO_TICKS(200));
        uint8_t version[6] = {};
        uint8_t response[8] = {};
        const uint8_t sam[] = {0x14, 0x01, 0x14, 0x00}; // Normal mode，不使用 IRQ 线。
        // Exit LowVbat before querying firmware. A valid new command also cancels a pending
        // operation (UM0701-02 section 6.2.2.2); do not insert a short host ACK before this wake frame.
        if (command(sam, sizeof(sam), response, sizeof(response), 1000, nullptr, true) != 2)
        {
            Serial.printf("[BSP][NFC] SAM 正常模式唤醒失败：ACK=%u response=%d detail=%s\n",
                s_lastCommand.ack, s_lastCommand.responseLength,
                s_lastCommand.failure ? s_lastCommand.failure : "unexpected response length");
            return false;
        }
        if (!firmwareVersion(version))
        {
            Serial.printf("[BSP][NFC] GetFirmwareVersion 失败：ACK=%u response=%d detail=%s\n",
                s_lastCommand.ack, s_lastCommand.responseLength,
                s_lastCommand.failure ? s_lastCommand.failure : "unexpected firmware response");
            return false;
        }
        const uint8_t retries[] = {0x32, 0x05, 0xFF, 0x01, 0x00}; // 寻卡只尝试一次，后台负责重复轮询。
        const uint8_t rfOn[] = {0x32, 0x01, 0x01};
        if (command(retries, sizeof(retries), response, sizeof(response)) != 2 ||
            command(rfOn, sizeof(rfOn), response, sizeof(response)) != 2)
        {
            Serial.printf("[BSP][NFC] PN532 SAM/射频配置失败：cmd=%02X ACK=%u response=%d detail=%s\n",
                s_lastCommand.command, s_lastCommand.ack, s_lastCommand.responseLength,
                s_lastCommand.failure ? s_lastCommand.failure : "unexpected response length");
            return false;
        }
        s_ready = true;
        Serial.printf("[BSP][NFC] PN532 固件 %u.%u，HSU 读卡就绪。\n", version[3], version[4]);
        return true;
    }

    bool HealthCheck()
    {
        BusLock lock;
        uint8_t version[6] = {};
        return lock && s_ready && firmwareVersion(version);
    }

    bool SetRfField(bool enabled)
    {
        BusLock lock;
        if (!lock || !s_ready) return false;
        const uint8_t cmd[] = {0x32, 0x01, static_cast<uint8_t>(enabled ? 0x01 : 0x00)};
        uint8_t response[2] = {};
        return command(cmd, sizeof(cmd), response, sizeof(response)) == 2;
    }

    bool ReadPassiveTarget(uint8_t *uid, uint8_t *uidLen, uint8_t *sak, uint16_t timeoutMs, uint8_t *atqa)
    {
        BusLock lock;
        if (uidLen) *uidLen = 0;
        if (sak) *sak = 0;
        if (atqa) { atqa[0] = 0; atqa[1] = 0; }
        if (!lock || !s_ready || !uid || !uidLen || !sak) return false;
        s_lastUserPage = 15;
        s_target = 0;
        const uint8_t cmd[] = {0x4A, 0x01, 0x00};
        uint8_t response[80] = {};
        const int count = command(cmd, sizeof(cmd), response, sizeof(response), timeoutMs);
        if (count < 8 || response[2] != 1 || response[3] == 0) return false;
        const uint8_t size = response[7];
        if ((size != 4 && size != 7 && size != 10) || count < 8 + size) return false;
        s_target = response[3];
        *sak = response[6];
        if (atqa) memcpy(atqa, response + 4, 2); // 手册 SENS_RES 顺序：MSB、LSB。
        *uidLen = size;
        memcpy(uid, response + 8, size);
        return true;
    }

    bool ReadTypeBInfo(uint8_t atqb[12], uint16_t timeoutMs)
    {
        BusLock lock;
        if (atqb) memset(atqb, 0, 12);
        if (!lock || !s_ready || !atqb) return false;
        s_lastUserPage = 15;
        s_target = 0;
        // 106 kbps Type B，AFI=0（所有应用），使用默认时隙轮询。
        const uint8_t cmd[] = {0x4A, 0x01, 0x03, 0x00};
        uint8_t response[80] = {};
        const int count = command(cmd, sizeof(cmd), response, sizeof(response), timeoutMs);
        // D5 4B NbTg Tg ATQB[12] ATTRIB_RES_LEN ATTRIB_RES[]。
        if (count < 17 || response[2] != 1 || response[3] == 0 ||
            response[4] != 0x50 || count != 17 + response[16]) return false;
        memcpy(atqb, response + 4, 12);
        s_target = response[3];
        return true;
    }

    bool MifareAuth(const uint8_t *uid, uint8_t uidLen, uint8_t block, const uint8_t key[6])
    {
        BusLock lock;
        if (!lock || !s_ready || !s_target || !uid || !key ||
            (uidLen != 4 && uidLen != 7 && uidLen != 10)) return false;
        uint8_t cmd[14] = {0x40, s_target, 0x60, block};
        memcpy(cmd + 4, key, 6);
        memcpy(cmd + 10, uid + uidLen - 4, 4);
        uint8_t response[3] = {};
        return command(cmd, sizeof(cmd), response, sizeof(response)) == 3 && response[2] == 0;
    }

    bool MifareReadBlock(uint8_t block, uint8_t data[16])
    {
        BusLock lock;
        return lock && readCardData(block, data);
    }

    bool NtagReadFourPages(uint8_t startPage, uint8_t data[16])
    {
        BusLock lock;
        return lock && readCardData(startPage, data);
    }

    uint16_t NtagDetectUserBytes()
    {
        BusLock lock;
        if (!lock || !s_ready || !s_target) return 0;
        s_lastUserPage = 15;
        // InCommunicateThru carries GET_VERSION verbatim (60h is also Classic AUTH A).
        const uint8_t cmd[] = {0x42, 0x60};
        uint8_t reply[11] = {};
        const uint8_t prefix[] = {0x00, 0x04, 0x04, 0x02, 0x01, 0x00};
        if (command(cmd, sizeof(cmd), reply, sizeof(reply)) != sizeof(reply) ||
            reply[2] != 0 || memcmp(reply + 3, prefix, sizeof(prefix)) || reply[10] != 0x03)
            return 0;
        switch (reply[9])
        {
        case 0x0F: s_lastUserPage = 39; break;
        case 0x11: s_lastUserPage = 129; break;
        case 0x13: s_lastUserPage = 225; break;
        default: return 0;
        }
        return (s_lastUserPage - 3) * 4;
    }

    bool MifareWriteBlock(uint8_t block, const uint8_t data[16])
    {
        BusLock lock;
        const bool trailer = block < 128 ? block % 4 == 3 : (block - 128) % 16 == 15;
        if (!lock || !s_ready || !s_target || !data || block == 0 || trailer) return false;
        // NXP UM0701-02 §7.3.8: PN532 handles the two-stage Classic WRITE exchange.
        uint8_t cmd[20] = {0x40, s_target, 0xA0, block};
        memcpy(cmd + 4, data, 16);
        uint8_t response[3] = {};
        return command(cmd, sizeof(cmd), response, sizeof(response), 300) == 3 && response[2] == 0;
    }

    bool NtagWritePage(uint8_t page, const uint8_t data[4])
    {
        BusLock lock;
        if (!lock || !s_ready || !s_target || !data || page < 4 || page > s_lastUserPage) return false;
        uint8_t cmd[8] = {0x40, s_target, 0xA2, page};
        memcpy(cmd + 4, data, 4);
        uint8_t response[3] = {};
        return command(cmd, sizeof(cmd), response, sizeof(response), 300) == 3 && response[2] == 0;
    }

    bool Sleep()
    {
        BusLock lock;
        if (!lock) return false;
        const bool wasReady = s_ready;
        s_ready = false;
        s_target = 0;
        if (!wasReady) return false;
        uint8_t response[4] = {};
        const uint8_t rfOff[] = {0x32, 0x01, 0x00};
        const uint8_t powerDown[] = {0x16, 0x10, 0x00}; // bit4: HSU 唤醒，关闭 IRQ 通知。
        (void)command(rfOff, sizeof(rfOff), response, sizeof(response));
        return command(powerDown, sizeof(powerDown), response, sizeof(response)) == 3 && response[2] == 0;
    }

    void Wakeup()
    {
        BusLock lock;
        if (!lock) return;
        s_ready = false;
        s_target = 0;
        wakeUart();
    }
}
