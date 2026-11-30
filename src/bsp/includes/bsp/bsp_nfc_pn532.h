/*
【模块职责】PN532 HSU/UART 板级驱动；默认 115200、8N1，使用 GPIO43（TX）/GPIO44（RX），对应 WROOM 模组第37/36脚。
【硬件要求】模块上电前选择 HSU 模式；不使用旧 SPI 或 RESET 引脚。
*/
#pragma once
#include <Arduino.h>

namespace BSP::NfcPn532
{
    bool Begin(bool longBootWait = true);
    bool Reinitialize(const char *reason, bool longBootWait = false);
    bool IsReady();
    void MarkOffline();
    bool HealthCheck();
    // 立即控制 13.56MHz 射频场；返回 PN532 命令确认，实际波形需测量。
    bool SetRfField(bool enabled);
    // uid 至少 10 字节；返回 UID、长度及卡片 SAK，供系统区分 Classic 与 NTAG。
    bool ReadPassiveTarget(uint8_t *uid, uint8_t *uidLen, uint8_t *sak,
                           uint16_t timeoutMs = 90, uint8_t *atqa = nullptr);
    // 标准 Type B 激活响应；atqb 至少 12 字节，其中 [1..4] 为 PUPI（不保证是永久卡号）。
    bool ReadTypeBInfo(uint8_t atqb[12], uint16_t timeoutMs = 150);
    bool MifareAuth(const uint8_t *uid, uint8_t uidLen, uint8_t block, const uint8_t key[6]);
    bool MifareReadBlock(uint8_t block, uint8_t data[16]);
    // 只写数据块；拒绝厂商块和扇区尾块，认证由调用方先完成。
    bool MifareWriteBlock(uint8_t block, const uint8_t data[16]);
    bool NtagReadFourPages(uint8_t startPage, uint8_t data[16]);
    // GET_VERSION 识别 NTAG213/215/216，返回用户区物理字节数；其它型号返回 0。
    uint16_t NtagDetectUserBytes();
    // 默认仅允许 4..15；识别成功后可写当前卡的用户页，重新选卡时恢复默认范围。
    bool NtagWritePage(uint8_t page, const uint8_t data[4]);
    // 关闭 RF，PowerDown 保留 HSU 唤醒；返回芯片是否确认进入低功耗。
    bool Sleep();
    void Wakeup();
}
