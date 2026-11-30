#include <Arduino.h>
#include <USB.h>
#include <algorithm>
#include "bsp/bsp_board.h"
#include "bsp/bsp_nfc_pn532.h"

namespace nfc = BSP::NfcPn532;

namespace
{
    // The production reader scans NTAG pages 4..63 and Classic sectors 1..15.
    constexpr size_t kType2ReaderBytes = 240;
    constexpr uint8_t kBlankKey[6] = {255, 255, 255, 255, 255, 255};

    struct Card
    {
        uint8_t uid[10] = {};
        uint8_t uidLength = 0;
        uint8_t sak = 0;
        char id[21] = {};
        size_t capacity = 0;     // Contiguous, checked area usable by the terminal.
        size_t offset = 0;       // Preserve Type 2 control TLVs before the NDEF TLV.
        size_t unit = 0;
    };

    uint8_t contents[888];
    char input[1500];
    size_t inputLength = 0;
    bool discardLine = false;

    // Accept NULL padding and lock descriptors whose lock bytes lie beyond the CC data area.
    bool findNdef(Card &card, size_t size)
    {
        size_t pos = 0;
        while (pos < size)
        {
            const uint8_t type = contents[pos];
            if (type == 0)
            {
                ++pos;
                continue;
            }
            if (type == 1 && pos + 5 <= size && contents[pos + 1] == 3)
            {
                const uint8_t loc = contents[pos + 2];
                const size_t pageBytes = 1u << (contents[pos + 4] & 15);
                const size_t lockOffset = (loc >> 4) * pageBytes + (loc & 15);
                if (lockOffset < 16 + size) return false;
                pos += 5;
                continue;
            }
            card.offset = pos;
            if (type == 0xFE) return true;
            if (type != 3 || pos + 2 > size) return false;
            size_t length = contents[++pos];
            if (length == 255)
            {
                if (pos + 2 >= size) return false;
                length = (contents[pos+1] << 8) | contents[pos+2];
                pos += 2;
            }
            ++pos;
            if (length > size - pos) return false;
            Serial.printf("existing_ndef_bytes=%u\n", unsigned(length));
            for (pos += length; pos < size && contents[pos] == 0; ++pos) {}
            return pos == size || contents[pos] == 0xFE;
        }
        // A tag filled with NULL TLVs may start a new record at byte zero.
        return card.offset == 0 && contents[0] == 0 &&
               std::all_of(contents, contents + size, [](uint8_t value) { return value == 0; });
    }

    void inspectType2(Card &card)
    {
        uint8_t header[16];
        if (!nfc::NtagReadFourPages(0, header))
        {
            Serial.println("Type 2 header unreadable; capacity unknown.");
            return;
        }
        const size_t ccBytes = header[14] * 8u;
        const bool validCC = header[12] == 0xE1 && header[13] == 0x10 && ccBytes;
        if (validCC) Serial.printf("cc_data_bytes=%u\n", unsigned(ccBytes));
        const uint16_t physical = nfc::NtagDetectUserBytes();
        if (!physical)
        {
            Serial.println("Unrecognized Type 2 model; write disabled.");
            return;
        }
        Serial.printf("NTAG%u user_bytes=%u\n", physical == 144 ? 213 : physical == 504 ? 215 : 216, physical);
        if (!validCC || ccBytes > physical) return;
        uint8_t config[16];
        if (!nfc::NtagReadFourPages(4 + physical / 4, config)) return;
        if (header[15] || (header[10] & 0xF0) || header[11] || config[0] || config[1] ||
            (config[4] & 0xC0) || config[7] != 0xFF)
        {
            Serial.println("Read-only here: lock bits, access control or UID mirror enabled.");
            return;
        }
        for (size_t i = 0; i < ccBytes; i += 16)
        {
            uint8_t block[16];
            if (!nfc::NtagReadFourPages(4 + i / 4, block)) return;
            memcpy(contents + i, block, std::min(sizeof(block), ccBytes - i));
        }
        if (!findNdef(card, ccBytes))
        {
            Serial.println("Unsupported TLV layout; existing records protected.");
            return;
        }
        card.unit = 4;
        card.capacity = std::min(ccBytes, kType2ReaderBytes);
    }

    uint8_t classicBlock(size_t offset)
    {
        const size_t index = offset / 16;
        return 4 + (index / 3) * 4 + index % 3;
    }

    void inspectClassic(Card &card)
    {
        const size_t bytes = card.sak == 0x09 ? 320 : card.sak == 0x08 ? 1024 : 4096;
        Serial.printf("Classic nominal_bytes=%u\n", unsigned(bytes));
        const size_t sectors = card.sak == 0x09 ? 5 : 16;
        // This writer uses blank-key transport sectors only. A trailer is read, never written.
        for (size_t sector = 1; sector < sectors; ++sector)
        {
            const uint8_t block = 4 * sector;
            uint8_t trailer[16];
            if (!nfc::MifareAuth(card.uid, card.uidLength, block, kBlankKey) ||
                !nfc::MifareReadBlock(block + 3, trailer) ||
                trailer[6] != 0xFF || trailer[7] != 0x07 || trailer[8] != 0x80) break;
            for (unsigned i = 0; i < 3; ++i)
            {
                if (!nfc::MifareReadBlock(block + i, contents + card.capacity)) return;
                card.capacity += 16;
            }
        }
        card.unit = 16;
    }

    size_t maxText(const Card &card)
    {
        // Type 2: TLV + short NDEF Text record (language en) + terminator. Classic: raw text + FE.
        const size_t overhead = card.unit == 4 ? 10 : 1;
        if (card.offset + overhead >= card.capacity) return 0;
        return card.capacity - card.offset - overhead;
    }

    bool inspect(Card &card)
    {
        // Reset RF and Classic authentication state between separate console requests.
        if (!nfc::IsReady() && !nfc::Begin(false)) return false;
        if (!nfc::SetRfField(false)) return false;
        delay(10);
        if (!nfc::SetRfField(true)) return false;
        delay(10);
        if (!nfc::ReadPassiveTarget(card.uid, &card.uidLength, &card.sak, 250))
        {
            Serial.println("No Type A tag selected.");
            return false;
        }
        for (uint8_t i = 0; i < card.uidLength; ++i)
            snprintf(card.id + 2*i, 3, "%02X", card.uid[i]);
        Serial.printf("uid=%s sak=%02X\n", card.id, card.sak);
        if (card.sak == 0) inspectType2(card);
        else if (card.sak == 8 || card.sak == 9 || card.sak == 0x18) inspectClassic(card);
        else Serial.println("Unknown capacity; unsupported tag.");
        Serial.printf("terminal_max_text_bytes=%u\n", unsigned(maxText(card)));
        return true;
    }

    bool writeUnit(const Card &card, size_t offset, const uint8_t *data)
    {
        uint8_t readback[16];
        if (card.unit == 4)
        {
            const uint8_t page = 4 + offset / 4;
            if (!nfc::NtagWritePage(page, data) || !nfc::NtagReadFourPages(page, readback)) return false;
        }
        else
        {
            const uint8_t block = classicBlock(offset);
            if (!nfc::MifareAuth(card.uid, card.uidLength, block, kBlankKey) ||
                !nfc::MifareWriteBlock(block, data) || !nfc::MifareReadBlock(block, readback)) return false;
        }
        return memcmp(readback, data, card.unit) == 0;
    }

    bool writeText(const Card &card, const char *text, size_t length)
    {
        // A rejected auth in a later sector can invalidate the Classic session used for INFO.
        if (card.unit == 16)
        {
            if (!nfc::SetRfField(false)) return false;
            delay(10);
            if (!nfc::SetRfField(true)) return false;
            delay(10);
            uint8_t uid[10], uidLength, sak;
            if (!nfc::ReadPassiveTarget(uid, &uidLength, &sak, 250) || sak != card.sak ||
                uidLength != card.uidLength || memcmp(uid, card.uid, uidLength)) return false;
        }
        size_t pos = card.offset;
        if (card.unit == 4)
        {
            const uint8_t prefix[] = {3, uint8_t(length + 7), 0xD1, 1, uint8_t(length + 3), 'T', 2, 'e', 'n'};
            memcpy(contents + pos, prefix, sizeof(prefix));
            pos += sizeof(prefix);
        }
        memcpy(contents + pos, text, length);
        contents[pos + length] = 0xFE;
        // Hide a partially written message from the production reader until the last verified write.
        const size_t first = card.offset - card.offset % card.unit;
        uint8_t pending[16] = {};
        memcpy(pending, contents + first, card.offset - first);
        pending[card.offset - first] = 0xFE;
        if (!writeUnit(card, first, pending)) return false;
        for (size_t offset = first + card.unit; offset <= pos + length; offset += card.unit)
            if (!writeUnit(card, offset, contents + offset)) return false;
        return writeUnit(card, first, contents + first);
    }

    void handleLine()
    {
        if (!strcmp(input, "INFO"))
        {
            Card card;
            inspect(card);
            return;
        }
        char *space = nullptr;
        if (strncmp(input, "WRITE ", 6) || !(space = strchr(input + 6, ' ')))
        {
            Serial.println("INFO | WRITE <uid> <text>   (UTF-8; use \\n for a new line)");
            return;
        }
        *space = 0;
        Card card;
        if (!inspect(card) || strcasecmp(input + 6, card.id))
        {
            Serial.println("Write refused: tag changed or absent.");
            return;
        }
        char *payload = space + 1;
        size_t n = 0;
        for (size_t i = 0; payload[i]; ++i)
        {
            if (payload[i] == '\\' && payload[i+1] == 'n') { payload[n++] = '\n'; ++i; }
            else if (payload[i] == '\\' && payload[i+1] == '\\') { payload[n++] = '\\'; ++i; }
            else payload[n++] = payload[i];
        }
        if (!n || n > maxText(card))
        {
            Serial.println("Write refused: empty, oversized or unsupported.");
            return;
        }
        Serial.println(writeText(card, payload, n) ? "OK: write verified" : "ERROR: write incomplete; inspect and retry.");
    }
}

void setup()
{
    BSP::Board::BeginEarly();  // Hold amplifier shutdown low for the entire session.
    CDCSerial.Configure(2048, 0);
    CDCSerial.begin(115200);
    CDCSerial.enableReboot(true);
    USB.VID(0x303A);
    USB.PID(0x0002);
    USB.serialNumber("__MAC__");
    USB.productName("Prescript silent NFC writer");
    USB.begin();
    nfc::Begin();
    Serial.println("Silent NFC writer ready. Send INFO.");
}

void loop()
{
    while (CDCSerial.available())
    {
        int c = CDCSerial.read();
        if (c < 0) break;
        if (c == '\n' || c == '\r')
        {
            if (discardLine) Serial.println("Invalid or oversized line discarded.");
            else if (inputLength) { input[inputLength] = 0; handleLine(); }
            inputLength = 0;
            discardLine = false;
        }
        else if (c == 0 || inputLength >= sizeof(input) - 1) discardLine = true;
        else if (!discardLine) input[inputLength++] = char(c);
    }
    CDCSerial.Service();
    delay(2);
}
