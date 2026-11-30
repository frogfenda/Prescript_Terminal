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

    // NFC.RANDOM 与 NFC.SEQUENCE 后的每个非空行均为一条协议命令。
    // 只在第一个已注册命令之前寻找标记，兼容 NDEF 前导字节。
    enum class Mode { All, Random, Sequence };
    Mode FindPayload(const char *text, size_t length, size_t firstCommandOffset, TextSpan &payload);
    bool PickCommand(TextSpan payload, uint32_t index, size_t maxCommandBytes, TextSpan &command, size_t &next);

    // The shortest command is "A.B"; including separators, 768 bytes fit at most 192 options.
    constexpr size_t MaxPayloadBytes = 768;
    class RandomHistory
    {
    public:
        bool Pick(TextSpan payload, const uint8_t *uid, uint8_t length, uint32_t random,
                  size_t maxCommandBytes, TextSpan &command, size_t &index);
        void Accepted(size_t index);
    private:
        struct Entry {
            uint8_t uid[10], length;
            uint32_t content;
            uint8_t used[MaxPayloadBytes / 4 / 8];
            size_t drawn;
        };
        Entry entries_[16] = {};
    };

    // Keep progress for the 16 most recently advanced cards during this boot.
    class SequenceHistory
    {
    public:
        size_t Position(const uint8_t *uid, uint8_t length) const;
        void Advance(const uint8_t *uid, uint8_t length, size_t next);
    private:
        struct Entry { uint8_t uid[10], length; size_t next; };
        Entry entries_[16] = {};
    };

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
