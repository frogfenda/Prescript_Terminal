#pragma once

#include <stddef.h>
#include <stdint.h>

// NFC 卡片格式与在场状态；不访问硬件，也不执行命令。
namespace SysNfcCard
{
    struct TextSpan
    {
        const char *data;
        size_t length;
    };

    // 随机卡首行标记为 NFC.RANDOM，后面每个非空行是一条原有格式的命令。
    // 只在第一个已注册命令之前寻找标记，兼容 NDEF 前导字节。
    bool FindRandomPayload(const char *text, size_t length, size_t firstCommandOffset, TextSpan &payload);
    bool PickRandomCommand(TextSpan payload, uint32_t randomValue, size_t maxCommandBytes, TextSpan &command);

    class Presence
    {
    public:
        Presence();
        bool ShouldRead(const uint8_t *uid, uint8_t length);
        void Accepted(const uint8_t *uid, uint8_t length);
        void Miss();
        void Reset();

    private:
        uint8_t uid_[10];
        uint8_t length_;
        uint8_t misses_;
    };
}
