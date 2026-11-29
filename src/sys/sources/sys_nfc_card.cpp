#include "sys/sys_nfc_card.h"
#include "sys/sys_protocol.h"

#include <string.h>

namespace
{
    bool NextLine(SysNfcCard::TextSpan text, size_t &cursor, SysNfcCard::TextSpan &line)
    {
        while (cursor < text.length)
        {
            size_t begin = cursor;
            while (cursor < text.length && text.data[cursor] != '\n')
                ++cursor;
            size_t end = cursor;
            if (cursor < text.length)
                ++cursor;
            while (begin < end && static_cast<uint8_t>(text.data[begin]) <= ' ')
                ++begin;
            while (end > begin && static_cast<uint8_t>(text.data[end - 1]) <= ' ')
                --end;
            if (begin != end)
            {
                line.data = text.data + begin;
                line.length = end - begin;
                return true;
            }
        }
        return false;
    }
}

namespace SysNfcCard
{
    bool FindRandomPayload(const char *text, size_t length, size_t firstCommandOffset, TextSpan &payload)
    {
        static const char marker[] = "NFC.RANDOM";
        const size_t markerLength = sizeof(marker) - 1;
        payload.data = 0;
        payload.length = 0;
        if (!text || firstCommandOffset > length)
            return false;

        for (size_t i = 0; i + markerLength <= firstCommandOffset; ++i)
        {
            if (memcmp(text + i, marker, markerLength) != 0)
                continue;
            size_t end = i + markerLength;
            while (end < firstCommandOffset && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r'))
                ++end;
            if (end < firstCommandOffset && text[end] == '\n')
            {
                payload.data = text + end + 1;
                payload.length = length - end - 1;
                return true;
            }
        }
        return false;
    }

    bool PickRandomCommand(TextSpan payload, uint32_t randomValue, size_t maxCommandBytes, TextSpan &command)
    {
        command.data = 0;
        command.length = 0;
        if (!payload.data)
            return false;
        size_t cursor = 0;
        size_t count = 0;
        TextSpan line;
        while (NextLine(payload, cursor, line))
        {
            SysCmdHead head;
            if (line.length > maxCommandBytes || !SysProtocol_ParseHead(line.data, line.length, head))
                return false;
            ++count;
        }
        if (!count)
            return false;

        size_t selected = randomValue % count;
        cursor = 0;
        while (NextLine(payload, cursor, line))
        {
            if (selected-- == 0)
            {
                command = line;
                return true;
            }
        }
        return false;
    }

    Presence::Presence() : length_(0), misses_(0) {}

    bool Presence::ShouldRead(const uint8_t *uid, uint8_t length)
    {
        misses_ = 0;
        if (length_ && uid && length == length_ && memcmp(uid_, uid, length_) == 0)
            return false;
        Reset();
        return true;
    }

    void Presence::Accepted(const uint8_t *uid, uint8_t length)
    {
        if (!uid || !length || length > sizeof(uid_))
            return;
        memcpy(uid_, uid, length);
        length_ = length;
        misses_ = 0;
    }

    void Presence::Miss()
    {
        // 单次寻卡失败不视为移卡，避免射频瞬断导致同一张卡再次触发。
        if (length_ && ++misses_ >= 3)
            Reset();
    }

    void Presence::Reset()
    {
        length_ = 0;
        misses_ = 0;
    }
}
