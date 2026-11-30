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
    Mode FindPayload(const char *text, size_t length, size_t firstCommandOffset, TextSpan &payload)
    {
        struct Marker { const char *text; size_t length; Mode mode; };
        static const Marker markers[] = {{"NFC.RANDOM", 10, Mode::Random}, {"NFC.SEQUENCE", 12, Mode::Sequence}};
        payload.data = 0;
        payload.length = 0;
        if (!text || firstCommandOffset > length)
            return Mode::All;

        for (const auto &marker : markers)
        {
            for (size_t i = 0; i + marker.length < firstCommandOffset; ++i)
            {
                if (memcmp(text + i, marker.text, marker.length)) continue;
                size_t end = i + marker.length;
                while (end < firstCommandOffset && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r')) ++end;
                if (end >= firstCommandOffset || text[end] != '\n') continue;
                payload.data = text + end + 1;
                payload.length = length - end - 1;
                return marker.mode;
            }
        }
        return Mode::All;
    }

    static size_t CommandCount(TextSpan payload, size_t maxCommandBytes)
    {
        if (!payload.data)
            return 0;
        size_t cursor = 0;
        size_t count = 0;
        TextSpan line;
        while (NextLine(payload, cursor, line))
        {
            SysCmdHead head;
            if (line.length > maxCommandBytes || !SysProtocol_ParseHead(line.data, line.length, head))
                return 0;
            ++count;
        }
        return count;
    }

    static bool CommandAt(TextSpan payload, size_t selected, TextSpan &command)
    {
        size_t cursor = 0;
        TextSpan line;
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

    bool PickCommand(TextSpan payload, uint32_t index, size_t maxCommandBytes, TextSpan &command, size_t &next)
    {
        command = {};
        const size_t count = CommandCount(payload, maxCommandBytes);
        if (!count) return false;
        const size_t selected = index % count;
        next = (selected + 1) % count;
        return CommandAt(payload, selected, command);
    }

    bool RandomHistory::Pick(TextSpan payload, const uint8_t *uid, uint8_t length, uint32_t random,
                             size_t maxCommandBytes, TextSpan &command, size_t &index)
    {
        command = {};
        if (!uid || !length || length > sizeof(entries_[0].uid) || payload.length > MaxPayloadBytes) return false;
        const size_t count = CommandCount(payload, maxCommandBytes);
        if (!count || count > sizeof(entries_[0].used) * 8) return false;

        uint32_t content = 2166136261u;
        for (size_t i = 0; i < payload.length; ++i)
            content = (content ^ static_cast<uint8_t>(payload.data[i])) * 16777619u;
        size_t slot = 0;
        while (slot < 16 && entries_[slot].length &&
               !(entries_[slot].length == length && !memcmp(entries_[slot].uid, uid, length))) ++slot;
        Entry card{};
        if (slot < 16 && entries_[slot].length && entries_[slot].content == content && entries_[slot].drawn < count)
            card = entries_[slot];
        else
        {
            if (slot == 16) --slot;
            memcpy(card.uid, uid, length);
            card.length = length;
            card.content = content;
        }
        memmove(entries_ + 1, entries_, slot * sizeof(Entry));
        entries_[0] = card;
        size_t rank = random % (count - card.drawn);
        for (index = 0; index < count; ++index)
        {
            if (card.used[index / 8] & (1u << (index % 8))) continue;
            if (rank-- == 0) return CommandAt(payload, index, command);
        }
        return false;
    }

    void RandomHistory::Accepted(size_t index)
    {
        entries_[0].used[index / 8] |= 1u << (index % 8);
        ++entries_[0].drawn;
    }

    Presence::Presence() : length_(0), misses_(0) {}

    size_t SequenceHistory::Position(const uint8_t *uid, uint8_t length) const
    {
        if (!uid || !length || length > 10) return 0;
        for (const Entry &entry : entries_)
            if (entry.length == length && !memcmp(uid, entry.uid, length)) return entry.next;
        return 0;
    }

    void SequenceHistory::Advance(const uint8_t *uid, uint8_t length, size_t next)
    {
        if (!uid || !length || length > 10) return;
        size_t slot = 0;
        while (slot + 1 < sizeof(entries_) / sizeof(Entry) && entries_[slot].length &&
               !(entries_[slot].length == length && !memcmp(uid, entries_[slot].uid, length))) ++slot;
        memmove(entries_ + 1, entries_, slot * sizeof(Entry));
        entries_[0].length = length;
        memcpy(entries_[0].uid, uid, length);
        entries_[0].next = next;
    }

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
