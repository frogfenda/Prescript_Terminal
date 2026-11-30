/*
【模块职责】蓝牙指令框架实现（协议 v2）：组表、参数校验、回包编码、列表流调度、串口调试来源和 SYS 组。
【数据流】命令行队列 → SysCommand_Update（主循环）→ 解析请求头 → 查组/查命令 → 来源与语言锁检查
→ 拆分并校验参数 → 处理函数或列表流 → ACK / DAT 行写入蓝牙发送缓冲（串口来源则打印到串口）。
【重要约束】
- 请求在同一轮主循环冻结回包快照；之后只分批发送已冻结的字节，界面/日历修改不会改变本次结果。
- 一个请求完成发送前不执行下一请求；拥塞时保留 DAT/ACK，逐轮重试，不重跑业务处理函数。
- NFC 来源没有回传通道，回包只写串口日志摘要。
*/
#include "sys/sys_command_registry.h"
#include "sys/sys_ble.h"
#include "sys/sys_protocol.h"
#include "sys/sys_psram_json.h"
#include "sys/app_manager.h"
#include "lang/terminal_lang.h"
#if defined(ARDUINO_ARCH_ESP32)
#include "sys/storage/sys_usb_cdc_serial.h"
#endif
#include <ctype.h>
#include <stdint.h>
#include <string.h>

namespace
{
    constexpr uint8_t kProtocolVersion = 2;
    // 每轮主循环最多交给发送环的 DAT 数量；快照采集另受字节数和记录数上限约束。
    constexpr uint8_t kStreamRecordsPerLoop = 4;

    const SysCmdGroup *s_groups[PrescriptConst::MAX_CMD_GROUPS] = {};
    volatile uint8_t s_group_count = 0;

    // 只在主循环使用的大缓冲放在静态区，避免占用主循环栈。
    SysCmdLine s_line;
    SysCmdArgs s_args;
    SysCmdLineAssembler s_serial_assembler(SysCmdSource::Serial);

    const char *LevelText(SysCmdResultLevel level)
    {
        switch (level)
        {
        case SysCmdResultLevel::Warn:
            return "WARN";
        case SysCmdResultLevel::Error:
            return "ERR";
        case SysCmdResultLevel::Ok:
        default:
            return "OK";
        }
    }

    /**
     * 一次请求的回包作业。DAT 字节优先放入 PSRAM，ACK 使用固定数组，内存不足时仍能回错误。
     * 只在主循环使用；已执行的业务不会因发送重试再次运行，连接代次变化则释放整份旧作业。
     */
    struct ReplyJob
    {
        bool active = false;
        SysCmdSource source = SysCmdSource::Ble;
        uint32_t session = 0;
        char *bytes = nullptr;
        size_t capacity = 0;
        size_t used = 0;
        size_t sent = 0;
        uint32_t records = 0;
        const char *error = nullptr;
        char ack[PrescriptConst::CMD_LINE_MAX + 128] = {};
        bool has_ack = false;
        uint32_t last_progress_ms = 0;
    };
    ReplyJob s_reply;

    void ClearReplyData()
    {
        SysPsramJsonAllocator::Instance()->deallocate(s_reply.bytes);
        s_reply.bytes = nullptr;
        s_reply.capacity = s_reply.used = s_reply.sent = 0;
        s_reply.records = 0;
    }

    void ResetReply()
    {
        ClearReplyData();
        s_reply.active = false;
        s_reply.has_ack = false;
        s_reply.error = nullptr;
    }

    void BeginReply(SysCmdSource source, uint32_t session)
    {
        ResetReply();
        s_reply.active = true;
        s_reply.source = source;
        s_reply.session = session;
        s_reply.last_progress_ms = millis();
    }

    // 失败后丢弃整份未发送的快照，由最终 ACK 明确报错，不能以成功 END 交付一份残缺列表。
    bool FailReply(const char *code)
    {
        ClearReplyData();
        s_reply.error = code;
        return false;
    }

    bool ReserveReply(size_t needed)
    {
        if (needed <= s_reply.capacity)
            return true;
        size_t capacity = s_reply.capacity ? s_reply.capacity : 1024;
        while (capacity < needed)
            capacity *= 2;
        if (capacity > PrescriptConst::CMD_REPLY_MAX_BYTES + 1)
            capacity = PrescriptConst::CMD_REPLY_MAX_BYTES + 1;
        void *bytes = SysPsramJsonAllocator::Instance()->reallocate(s_reply.bytes, capacity);
        if (bytes == nullptr)
            return FailReply("OUT_OF_MEMORY");
        s_reply.bytes = static_cast<char *>(bytes);
        s_reply.capacity = capacity;
        return true;
    }

    /** 原子写一整行；false 表示暂时未交给传输层，作业必须保留该行重试。 */
    bool EmitLine(SysCmdSource source, const char *line, size_t length, uint32_t session)
    {
        switch (source)
        {
        case SysCmdSource::Ble:
            return SysBLE_Write(line, length, session);
        case SysCmdSource::Serial:
        {
            static constexpr char kSerialPrefix[] = "[蓝牙回包] ";
#if defined(ARDUINO_ARCH_ESP32)
            // USB CDC 环形缓冲仅 8 KiB；大块导出必须按剩余空间施压，避免覆盖未发分块。
            return CDCSerial.writePacketIfSpace(
                reinterpret_cast<const uint8_t *>(kSerialPrefix), sizeof(kSerialPrefix) - 1,
                reinterpret_cast<const uint8_t *>(line), length);
#else
            Serial.print(kSerialPrefix);
            Serial.print(line);
            return true;
#endif
        }
        case SysCmdSource::Nfc:
        default:
            if (strncmp(line, "ACK", 3) == 0)
                Serial.printf("[NFC] 卡片指令执行结果：%s", line);
            return true;
        }
    }

    /** ACK 先保存在固定区，只有成功交给来源后才释放请求，不受发送环暂时满的影响。 */
    void EmitAck(SysCmdSource, const char *id, const char *name, const SysOpResult &result)
    {
        const bool failed = s_reply.error != nullptr;
        const char *level = failed ? "ERR" : LevelText(result.level);
        const char *code = failed ? s_reply.error : (result.code ? result.code : "OK");
        const char *detail = failed ? "" : result.detail.c_str();
        const int length = snprintf(s_reply.ack, sizeof(s_reply.ack), "ACK%s%s:%s:%s:%s%s%s\n",
                                    id && id[0] ? "#" : "", id ? id : "", name, level, code,
                                    detail[0] ? ":" : "", detail);
        if (length < 0 || static_cast<size_t>(length) >= sizeof(s_reply.ack))
        {
            FailReply("REPLY_TOO_LARGE");
            snprintf(s_reply.ack, sizeof(s_reply.ack), "ACK%s%s:%s:ERR:REPLY_TOO_LARGE\n",
                     id && id[0] ? "#" : "", id ? id : "", name);
        }
        // ACK 细节允许冒号，但不能带真实换行或回车；保留最后的行结束符。
        for (size_t i = 0; s_reply.ack[i] && s_reply.ack[i + 1]; ++i)
            if (s_reply.ack[i] == '\n' || s_reply.ack[i] == '\r')
                s_reply.ack[i] = ' ';
        s_reply.has_ack = true;
    }

    /**
     * 把 DAT 编码进请求快照，不直接发 BLE。提前检查单行和快照上限，永久错误不会反复重试。
     * JSON 直接序列化到 PSRAM 字节区，避免为每条正文额外分配两个临时 String。
     */
    bool EmitData(SysCmdSource source, const char *id, const char *name, const JsonDocument &document)
    {
        if (s_reply.error)
            return false;
        if (document.overflowed())
            return FailReply("OUT_OF_MEMORY");
        char prefix[64];
        const int prefix_length = snprintf(prefix, sizeof(prefix), "DAT%s%s:%s:",
                                           id && id[0] ? "#" : "", id ? id : "", name);
        const size_t json_length = measureJson(document);
        const size_t length = static_cast<size_t>(prefix_length) + json_length + 1;
        size_t line_limit = PrescriptConst::BLE_TX_BUFFER_BYTES;
        if (source == SysCmdSource::Ble && SysBLE_TxCapacity() < line_limit)
            line_limit = SysBLE_TxCapacity();
        if (prefix_length < 0 || static_cast<size_t>(prefix_length) >= sizeof(prefix) || length > line_limit)
            return FailReply("REPLY_TOO_LARGE");
        if (s_reply.records >= PrescriptConst::CMD_REPLY_MAX_RECORDS ||
            length > PrescriptConst::CMD_REPLY_MAX_BYTES - s_reply.used)
            return FailReply("SNAPSHOT_TOO_LARGE");
        if (!ReserveReply(s_reply.used + length + 1))
            return false;
        char *line = s_reply.bytes + s_reply.used;
        memcpy(line, prefix, static_cast<size_t>(prefix_length));
        const size_t written = serializeJson(document, line + prefix_length, json_length + 1);
        if (written != json_length)
            return FailReply("OUT_OF_MEMORY");
        line[length - 1] = '\n';
        line[length] = '\0';
        s_reply.used += length;
        ++s_reply.records;
        return true;
    }

    /** 每轮至多交付四条 DAT；ACK 必须排在最后。发送失败只暂停，绝不重跑 Handler。 */
    void UpdateReply()
    {
        if (!s_reply.active)
            return;
        if (s_reply.source == SysCmdSource::Ble &&
            (!SysBLE_IsLinkReady() || s_reply.session != SysBLE_GetSession()))
        {
            ResetReply();
            return;
        }
        static constexpr uint32_t kSerialStallTimeoutMs = 3000;
        for (uint8_t step = 0; step < kStreamRecordsPerLoop && s_reply.sent < s_reply.used; ++step)
        {
            char *line = s_reply.bytes + s_reply.sent;
            const char *end = static_cast<const char *>(memchr(line, '\n', s_reply.used - s_reply.sent));
            const size_t length = static_cast<size_t>(end - line) + 1;
            // 串口 print 需要以零结尾，暂时替换下一行首字节，发送后恢复。
            const char saved = line[length];
            line[length] = '\0';
            const bool emitted = EmitLine(s_reply.source, line, length, s_reply.session);
            line[length] = saved;
            if (!emitted)
            {
                if (s_reply.source == SysCmdSource::Serial &&
                    static_cast<uint32_t>(millis() - s_reply.last_progress_ms) >= kSerialStallTimeoutMs)
                    ResetReply();
                return;
            }
            s_reply.sent += length;
            s_reply.last_progress_ms = millis();
        }
        if (s_reply.sent == s_reply.used && s_reply.has_ack)
        {
            if (EmitLine(s_reply.source, s_reply.ack, strlen(s_reply.ack), s_reply.session))
                ResetReply();
            else if (s_reply.source == SysCmdSource::Serial &&
                     static_cast<uint32_t>(millis() - s_reply.last_progress_ms) >= kSerialStallTimeoutMs)
                ResetReply();
        }
    }

    // ---------- 同步闪框（非阻塞）----------
    // 原实现在命令里 delay 循环约 200ms；现在每 15ms 画一帧，由 SysCommand_Update 推进。
    // 只画屏幕边框，不覆盖当前页面；同一帧内由外到内逐层降低亮度。
    int s_flash_intensity = -1;
    uint32_t s_flash_last_ms = 0;

    void StartSyncFlash()
    {
        s_flash_intensity = 255;
        s_flash_last_ms = 0;
    }

    // ---------- 列表快照 ----------
    const SysCmdSpec *FindSyncSpec(const SysCmdGroup *group)
    {
        for (uint8_t i = 0; i < group->cmd_count; ++i)
            if ((group->cmds[i].flags & CMD_SYNC) && group->cmds[i].stream)
                return &group->cmds[i];
        return nullptr;
    }

    /**
     * 在当前主循环连续读取列表，不让 UI、日历或语言切换夹在两条记录之间。
     * 每条立即编码到有界快照；快照建立不等待链路、不写文件，达到容量/记录上限立即失败。
     * 回调必须只读内存、无 I/O；发送仍由 UpdateReply 跨帧推进，快照内存发送结束或断开即释放。
     */
    bool CaptureGroup(SysCmdSource source, const char *id, const SysCmdGroup *group, const SysCmdSpec *spec)
    {
        char name[28];
        snprintf(name, sizeof(name), "%s.%s", group->code, spec->verb);
        for (uint32_t index = 0; index <= PrescriptConst::CMD_REPLY_MAX_RECORDS; ++index)
        {
            JsonDocument document(SysPsramJsonAllocator::Instance());
            const bool found = spec->stream(static_cast<uint16_t>(index), document);
            if (document.overflowed())
                return FailReply("OUT_OF_MEMORY");
            if (!found)
                return true;
            if (!EmitData(source, id, name, document))
                return false;
        }
        return FailReply("SNAPSHOT_TOO_LARGE");
    }

    void StartStream(SysCmdSource source, const char *id, const char *ack_name,
                     const SysCmdGroup *group, const SysCmdSpec *spec, bool sync_all)
    {
        if (sync_all)
        {
            for (uint8_t i = 0; i < s_group_count; ++i)
            {
                const SysCmdGroup *next = s_groups[i];
                const SysCmdSpec *list = FindSyncSpec(next);
                if (list && (next->sources & static_cast<uint8_t>(source)) &&
                    !CaptureGroup(source, id, next, list))
                    break;
            }
        }
        else
            CaptureGroup(source, id, group, spec);
        EmitAck(source, id, ack_name, SysOpResult::Ok("END", String(s_reply.records)));
    }

    // ---------- 参数校验 ----------

    // 严格十进制整数：可带一个负号，不允许空串、空格和其他字符。
    bool ParseInt(const char *text, int32_t &out)
    {
        if (text == nullptr || *text == '\0')
            return false;
        const char *p = text;
        bool negative = false;
        if (*p == '-')
        {
            negative = true;
            ++p;
        }
        if (*p == '\0')
            return false;
        int64_t value = 0;
        for (; *p; ++p)
        {
            if (*p < '0' || *p > '9')
                return false;
            value = value * 10 + (*p - '0');
            if (value > INT32_MAX)
                return false;
        }
        out = static_cast<int32_t>(negative ? -value : value);
        return true;
    }

    int MatchChoice(const char *choices, const char *value)
    {
        int index = 0;
        const char *start = choices;
        while (start && *start)
        {
            const char *bar = strchr(start, '|');
            const size_t length = bar ? static_cast<size_t>(bar - start) : strlen(start);
            if (strlen(value) == length && strncmp(start, value, length) == 0)
                return index;
            ++index;
            start = bar ? bar + 1 : nullptr;
        }
        return -1;
    }

    // 就地去掉字段首尾空白（字段位于 SysCmdArgs::buffer_ 内，可修改）。
    void TrimField(const char *&field, uint16_t &length)
    {
        char *begin = const_cast<char *>(field);
        while (length > 0 && isspace(static_cast<unsigned char>(*begin)))
        {
            ++begin;
            --length;
        }
        while (length > 0 && isspace(static_cast<unsigned char>(begin[length - 1])))
            --length;
        begin[length] = '\0';
        field = begin;
    }

    // ---------- Base64 / CRC32 / 分段上传暂存 ----------

    static constexpr char kBase64Alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    int Base64Value(char c)
    {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return 26 + (c - 'a');
        if (c >= '0' && c <= '9')
            return 52 + (c - '0');
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    }

    size_t EncodeBase64(const uint8_t *src, size_t len, char *out, size_t out_cap)
    {
        const size_t needed = ((len + 2) / 3) * 4;
        if (out == nullptr || out_cap <= needed)
            return 0;
        size_t o = 0;
        for (size_t i = 0; i < len; i += 3)
        {
            const uint32_t b0 = src[i];
            const bool has1 = (i + 1) < len;
            const bool has2 = (i + 2) < len;
            const uint32_t b1 = has1 ? src[i + 1] : 0;
            const uint32_t b2 = has2 ? src[i + 2] : 0;
            const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
            out[o++] = kBase64Alphabet[(triple >> 18) & 0x3F];
            out[o++] = kBase64Alphabet[(triple >> 12) & 0x3F];
            out[o++] = has1 ? kBase64Alphabet[(triple >> 6) & 0x3F] : '=';
            out[o++] = has2 ? kBase64Alphabet[triple & 0x3F] : '=';
        }
        out[o] = '\0';
        return o;
    }

    enum class Base64DecodeStatus : uint8_t
    {
        Ok,
        BadFormat,
        TooLarge,
    };

    // 严格 RFC 4648 解码：拒绝非法字符、非标准填充和多余尾位，避免截断或脏字节进入暂存区。
    Base64DecodeStatus DecodeBase64(const char *src, size_t len, uint8_t *out, size_t max_out, size_t &out_len)
    {
        out_len = 0;
        if (src == nullptr || len == 0 || (len % 4) != 0)
            return Base64DecodeStatus::BadFormat;

        size_t pad = 0;
        if (src[len - 1] == '=')
            ++pad;
        if (src[len - 2] == '=')
            ++pad;
        const size_t expected = (len / 4) * 3 - pad;
        if (expected == 0)
            return Base64DecodeStatus::BadFormat;
        if (expected > max_out)
            return Base64DecodeStatus::TooLarge;

        size_t o = 0;
        for (size_t i = 0; i < len; i += 4)
        {
            const bool last = (i + 4 == len);
            const char c0 = src[i], c1 = src[i + 1], c2 = src[i + 2], c3 = src[i + 3];
            const int v0 = Base64Value(c0);
            const int v1 = Base64Value(c1);
            if (v0 < 0 || v1 < 0)
                return Base64DecodeStatus::BadFormat;

            if (c2 == '=')
            {
                if (!last || c3 != '=' || (v1 & 0x0F) != 0)
                    return Base64DecodeStatus::BadFormat;
                out[o++] = static_cast<uint8_t>((v0 << 2) | (v1 >> 4));
            }
            else if (c3 == '=')
            {
                const int v2 = Base64Value(c2);
                if (!last || v2 < 0 || (v2 & 0x03) != 0)
                    return Base64DecodeStatus::BadFormat;
                out[o++] = static_cast<uint8_t>((v0 << 2) | (v1 >> 4));
                out[o++] = static_cast<uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2));
            }
            else
            {
                const int v2 = Base64Value(c2);
                const int v3 = Base64Value(c3);
                if (v2 < 0 || v3 < 0)
                    return Base64DecodeStatus::BadFormat;
                out[o++] = static_cast<uint8_t>((v0 << 2) | (v1 >> 4));
                out[o++] = static_cast<uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2));
                out[o++] = static_cast<uint8_t>(((v2 & 0x03) << 6) | v3);
            }
        }
        out_len = o;
        return Base64DecodeStatus::Ok;
    }

    bool ParseHexU32(const char *text, uint32_t &out)
    {
        if (text == nullptr || strlen(text) != 8)
            return false;
        uint32_t value = 0;
        for (size_t i = 0; i < 8; ++i)
        {
            const char c = text[i];
            uint32_t digit = 0;
            if (c >= '0' && c <= '9')
                digit = static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                digit = static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F')
                digit = static_cast<uint32_t>(10 + c - 'A');
            else
                return false;
            value = (value << 4) | digit;
        }
        out = value;
        return true;
    }

    struct XferUploadSession
    {
        bool active = false;
        uint32_t tid = 0;
        SysCmdSource source = SysCmdSource::Ble;
        uint32_t session = 0;
        char target[28] = {};
        const SysCmdGroup *group = nullptr;
        const SysCmdSpec *spec = nullptr;
        uint8_t *buffer = nullptr;
        size_t total_size = 0;
        size_t received = 0;
        uint32_t expected_crc32 = 0;
        uint32_t last_activity_ms = 0;
    };

    XferUploadSession s_xfer;
    uint32_t s_next_xfer_tid = 1;
    uint32_t s_last_expired_tid = 0;

    void ResetXfer()
    {
        if (s_xfer.buffer != nullptr)
        {
            SysPsramJsonAllocator::Instance()->deallocate(s_xfer.buffer);
            s_xfer.buffer = nullptr;
        }
        s_xfer = XferUploadSession{};
    }

    // 主循环每轮和 XFER 命令入口均调用：断连、代次切换或 15 秒无新块立即释放 PSRAM 暂存。
    void MaintainXfer()
    {
        if (!s_xfer.active)
            return;
        if (s_xfer.source == SysCmdSource::Ble &&
            (!SysBLE_IsLinkReady() || s_xfer.session != SysBLE_GetSession()))
        {
            Serial.printf("[分段传输] 蓝牙会话变更，丢弃未完成上传 #%lu。\n",
                          static_cast<unsigned long>(s_xfer.tid));
            ResetXfer();
            return;
        }
        if (static_cast<uint32_t>(millis() - s_xfer.last_activity_ms) >= PrescriptConst::XFER_TIMEOUT_MS)
        {
            s_last_expired_tid = s_xfer.tid;
            Serial.printf("[分段传输] 上传会话 #%lu 超时，已释放 %lu 字节暂存。\n",
                          static_cast<unsigned long>(s_xfer.tid),
                          static_cast<unsigned long>(s_xfer.total_size));
            ResetXfer();
        }
    }
}

/**
 * 框架内部操作的集合；声明为 SysCmdArgs / SysCmdCtx 的友元，用来填写它们的私有字段。
 */
struct SysCommandFramework
{
    /** 拆分并校验参数；失败时直接回 ACK 错误并返回 false。 */
    static bool PrepareArgs(SysCmdCtx &ctx, const SysCmdSpec &spec, const SysCmdHead &head)
    {
        SysCmdArgs &args = s_args;
        args.count_ = 0;
        args.present_ = 0;
        args.json_payload_ = nullptr;
        args.json_length_ = 0;

        if (spec.flags & CMD_JSON_PAYLOAD)
        {
            const char *begin = head.args;
            size_t len = head.args_length;
            while (begin && len > 0 && isspace(static_cast<unsigned char>(*begin)))
            {
                ++begin;
                --len;
            }
            while (begin && len > 0 && isspace(static_cast<unsigned char>(begin[len - 1])))
                --len;
            if (!begin || len == 0)
            {
                if (spec.flags & CMD_JSON_OPTIONAL)
                    return true;
                ctx.error("ARG_MISSING", "payload");
                return false;
            }
            if (len >= sizeof(args.buffer_))
            {
                ctx.error("TOO_LONG");
                return false;
            }
            memcpy(args.buffer_, begin, len);
            args.buffer_[len] = '\0';
            args.json_payload_ = args.buffer_;
            args.json_length_ = len;
            return true;
        }

        const bool rest_last = spec.arg_count > 0 && spec.args[spec.arg_count - 1].type == SysCmdArgType::Rest;
        int count = 0;
        if (spec.arg_count == 0)
        {
            if (head.args != nullptr && head.args_length > 0)
            {
                ctx.error("ARG_COUNT");
                return false;
            }
        }
        else
        {
            count = SysProtocol_SplitArgs(head.args, head.args_length, spec.arg_count, rest_last,
                                          args.buffer_, sizeof(args.buffer_), args.fields_, args.lengths_);
            if (count == SYS_PROTOCOL_ARGS_TOO_MANY)
            {
                ctx.error("ARG_COUNT");
                return false;
            }
            if (count == SYS_PROTOCOL_ARGS_NO_SPACE)
            {
                ctx.error("TOO_LONG");
                return false;
            }
        }

        args.count_ = spec.arg_count;
        for (uint8_t i = 0; i < spec.arg_count; ++i)
        {
            const SysCmdArgSpec &arg = spec.args[i];
            const bool optional = (arg.flags & ARG_OPTIONAL) != 0;
            if (i >= count)
            {
                if (optional)
                    continue;
                ctx.error("ARG_MISSING", arg.name);
                return false;
            }
            if (arg.flags & ARG_TRIM)
                TrimField(args.fields_[i], args.lengths_[i]);
            if (optional && args.lengths_[i] == 0)
                continue;

            switch (arg.type)
            {
            case SysCmdArgType::Int:
                if (!ParseInt(args.fields_[i], args.numbers_[i]))
                {
                    ctx.error(args.lengths_[i] == 0 ? "ARG_MISSING" : "ARG_FORMAT", arg.name);
                    return false;
                }
                if (args.numbers_[i] < arg.min || args.numbers_[i] > arg.max)
                {
                    ctx.error("ARG_RANGE", arg.name);
                    return false;
                }
                break;
            case SysCmdArgType::Choice:
                args.numbers_[i] = MatchChoice(arg.choices, args.fields_[i]);
                if (args.numbers_[i] < 0)
                {
                    ctx.error("ARG_RANGE", arg.name);
                    return false;
                }
                break;
            case SysCmdArgType::Str:
            case SysCmdArgType::Rest:
            default:
                if (static_cast<int32_t>(args.lengths_[i]) < arg.min)
                {
                    ctx.error(args.lengths_[i] == 0 ? "ARG_MISSING" : "ARG_LENGTH", arg.name);
                    return false;
                }
                if (arg.max > 0 && static_cast<int32_t>(args.lengths_[i]) > arg.max)
                {
                    ctx.error("ARG_LENGTH", arg.name);
                    return false;
                }
                break;
            }
            args.present_ |= static_cast<uint16_t>(1u << i);
        }
        return true;
    }

    static void InitCtx(SysCmdCtx &ctx, SysCmdSource source, uint32_t session, const char *id, const char *name)
    {
        ctx.source_ = source;
        ctx.session_ = session;
        snprintf(ctx.id_, sizeof(ctx.id_), "%s", id ? id : "");
        snprintf(ctx.name_, sizeof(ctx.name_), "%s", name ? name : "?");
        ctx.acked_ = false;
    }

    static bool FindTarget(const char *target, const SysCmdGroup *&out_group, const SysCmdSpec *&out_spec)
    {
        out_group = nullptr;
        out_spec = nullptr;
        if (target == nullptr)
            return false;
        SysCmdHead head;
        if (!SysProtocol_ParseHead(target, strlen(target), head) ||
            head.id[0] != '\0' || head.args != nullptr)
            return false;
        for (uint8_t i = 0; i < s_group_count; ++i)
        {
            if (strcmp(s_groups[i]->code, head.group) != 0)
                continue;
            out_group = s_groups[i];
            for (uint8_t j = 0; j < out_group->cmd_count; ++j)
            {
                if (strcmp(out_group->cmds[j].verb, head.verb) == 0)
                {
                    out_spec = &out_group->cmds[j];
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    static void XferBegin(SysCmdCtx &ctx, const SysCmdArgs &args)
    {
        MaintainXfer();
        JsonDocument doc(SysPsramJsonAllocator::Instance());
        const auto err = deserializeJson(doc, args.jsonPayload(), args.jsonLength());
        if (err == DeserializationError::NoMemory || doc.overflowed())
        {
            ctx.error("OUT_OF_MEMORY");
            return;
        }
        if (err || !doc.is<JsonObject>())
        {
            ctx.error("ARG_FORMAT", "payload");
            return;
        }
        if (s_xfer.active)
        {
            ctx.error("XFER_BUSY");
            return;
        }
        const char *target = doc["target"] | "";
        if (target[0] == '\0')
        {
            ctx.error("ARG_MISSING", "target");
            return;
        }
        const SysCmdGroup *group = nullptr;
        const SysCmdSpec *spec = nullptr;
        if (!FindTarget(target, group, spec))
        {
            ctx.error("UNKNOWN_TARGET", target);
            return;
        }
        if ((group->sources & static_cast<uint8_t>(ctx.source_)) == 0)
        {
            ctx.error("FORBIDDEN_SOURCE");
            return;
        }
        if ((spec->flags & CMD_ALLOW_XFER) == 0 || (spec->flags & CMD_JSON_PAYLOAD) == 0 || spec->handler == nullptr)
        {
            ctx.error("XFER_UNSUPPORTED", target);
            return;
        }
        if (!doc["size"].is<int64_t>())
        {
            ctx.error("ARG_FORMAT", "size");
            return;
        }
        const int64_t raw_size = doc["size"].as<int64_t>();
        if (raw_size <= 0)
        {
            ctx.error("ARG_RANGE", "size");
            return;
        }
        if (raw_size > static_cast<int64_t>(PrescriptConst::XFER_MAX_UPLOAD_BYTES))
        {
            ctx.error("TOO_LARGE");
            return;
        }
        uint32_t expected_crc = 0;
        if (!doc["crc32"].is<const char *>() || !ParseHexU32(doc["crc32"].as<const char *>(), expected_crc))
        {
            ctx.error("ARG_FORMAT", "crc32");
            return;
        }
        const size_t total_size = static_cast<size_t>(raw_size);
        uint8_t *buffer = static_cast<uint8_t *>(SysPsramJsonAllocator::Instance()->allocate(total_size + 1));
        if (buffer == nullptr)
        {
            ctx.error("OUT_OF_MEMORY");
            return;
        }

        uint32_t tid = s_next_xfer_tid++;
        if (s_next_xfer_tid == 0)
            s_next_xfer_tid = 1;
        s_last_expired_tid = 0;

        s_xfer.active = true;
        s_xfer.tid = tid;
        s_xfer.source = ctx.source_;
        s_xfer.session = ctx.session_;
        snprintf(s_xfer.target, sizeof(s_xfer.target), "%s.%s", group->code, spec->verb);
        s_xfer.group = group;
        s_xfer.spec = spec;
        s_xfer.buffer = buffer;
        s_xfer.total_size = total_size;
        s_xfer.received = 0;
        s_xfer.expected_crc32 = expected_crc;
        s_xfer.last_activity_ms = millis();

        JsonDocument reply(SysPsramJsonAllocator::Instance());
        reply["tid"] = tid;
        reply["chunk_max"] = PrescriptConst::XFER_CHUNK_MAX_BYTES;
        reply["timeout_ms"] = PrescriptConst::XFER_TIMEOUT_MS;
        ctx.data(reply);
        ctx.ok("READY");
    }

    static bool VerifyXferOwner(SysCmdCtx &ctx, uint32_t tid)
    {
        MaintainXfer();
        if (!s_xfer.active)
        {
            ctx.error(tid != 0 && tid == s_last_expired_tid ? "TRANSFER_EXPIRED" : "NO_TRANSFER");
            return false;
        }
        if (s_xfer.tid != tid || s_xfer.source != ctx.source_ ||
            (s_xfer.source == SysCmdSource::Ble && s_xfer.session != ctx.session_))
        {
            ctx.error("NO_TRANSFER");
            return false;
        }
        return true;
    }

    static void XferData(SysCmdCtx &ctx, const SysCmdArgs &args)
    {
        const uint32_t tid = static_cast<uint32_t>(args.num(0));
        if (!VerifyXferOwner(ctx, tid))
            return;
        const size_t offset = static_cast<size_t>(args.num(1));
        uint8_t decoded[PrescriptConst::XFER_CHUNK_MAX_BYTES];
        size_t decoded_len = 0;
        const Base64DecodeStatus status = DecodeBase64(args.str(2), args.len(2), decoded, sizeof(decoded), decoded_len);
        if (status == Base64DecodeStatus::TooLarge)
        {
            ctx.error("CHUNK_TOO_LARGE");
            return;
        }
        if (status != Base64DecodeStatus::Ok)
        {
            ctx.error("ARG_FORMAT", "data");
            return;
        }
        if (offset < s_xfer.received)
        {
            // 重复分片必须与已写入字节逐位一致才视为幂等重传；内容不一致按偏移冲突拒绝。
            if (offset + decoded_len <= s_xfer.received &&
                memcmp(s_xfer.buffer + offset, decoded, decoded_len) == 0)
            {
                s_xfer.last_activity_ms = millis();
                ctx.ok("DUP", String(static_cast<unsigned long>(s_xfer.received)));
                return;
            }
            ctx.error("OFFSET_MISMATCH");
            return;
        }
        if (offset != s_xfer.received)
        {
            ctx.error("OFFSET_MISMATCH");
            return;
        }
        if (decoded_len > s_xfer.total_size - s_xfer.received)
        {
            ctx.error("TOO_LARGE");
            return;
        }
        memcpy(s_xfer.buffer + s_xfer.received, decoded, decoded_len);
        s_xfer.received += decoded_len;
        s_xfer.last_activity_ms = millis();
        ctx.ok("CHUNK", String(static_cast<unsigned long>(s_xfer.received)));
    }

    static void XferCommit(SysCmdCtx &ctx, const SysCmdArgs &args)
    {
        const uint32_t tid = static_cast<uint32_t>(args.num(0));
        if (!VerifyXferOwner(ctx, tid))
            return;
        if (s_xfer.received != s_xfer.total_size)
        {
            ResetXfer();
            ctx.error("INCOMPLETE");
            return;
        }
        const uint32_t actual_crc = SysCommand_Crc32(s_xfer.buffer, s_xfer.total_size);
        if (actual_crc != s_xfer.expected_crc32)
        {
            ResetXfer();
            ctx.error("CHECKSUM_MISMATCH");
            return;
        }

        // 先从全局会话解绑暂存缓冲并清空槽位，再把完整原始 JSON 移交目标命令处理器执行。
        uint8_t *payload = s_xfer.buffer;
        const size_t payload_size = s_xfer.total_size;
        const SysCmdSpec *spec = s_xfer.spec;
        char target[28];
        snprintf(target, sizeof(target), "%s", s_xfer.target);
        s_xfer.buffer = nullptr;
        ResetXfer();

        payload[payload_size] = '\0';
        snprintf(ctx.name_, sizeof(ctx.name_), "%s", target);
        s_args.count_ = 0;
        s_args.present_ = 0;
        s_args.json_payload_ = reinterpret_cast<const char *>(payload);
        s_args.json_length_ = payload_size;

        spec->handler(ctx, s_args);

        s_args.json_payload_ = nullptr;
        s_args.json_length_ = 0;
        SysPsramJsonAllocator::Instance()->deallocate(payload);

        if (!ctx.acked())
            ctx.ok("DONE");
    }

    static void XferAbort(SysCmdCtx &ctx, const SysCmdArgs &args)
    {
        const uint32_t tid = static_cast<uint32_t>(args.num(0));
        if (!VerifyXferOwner(ctx, tid))
            return;
        ResetXfer();
        ctx.ok("ABORTED");
    }

    static void Execute(const SysCmdLine &line)
    {
        SysCmdCtx ctx;
        SysCmdHead head;
        if (!SysProtocol_ParseHead(line.text, line.length, head))
        {
            char name[28];
            char id[9];
            SysProtocol_ExtractReplyTarget(line.text, name, sizeof(name), id, sizeof(id));
            InitCtx(ctx, line.source, line.session, id, name);
            ctx.error("BAD_REQUEST");
            return;
        }

        char name[28];
        snprintf(name, sizeof(name), "%s.%s", head.group, head.verb);
        InitCtx(ctx, line.source, line.session, head.id, name);

        const SysCmdGroup *group = nullptr;
        for (uint8_t i = 0; i < s_group_count; ++i)
            if (strcmp(s_groups[i]->code, head.group) == 0)
                group = s_groups[i];
        if (group == nullptr)
        {
            ctx.error("UNKNOWN_GROUP");
            return;
        }
        if ((group->sources & static_cast<uint8_t>(line.source)) == 0)
        {
            Serial.printf("[指令框架] 来源 %u 不允许调用 %s，已拒绝。\n",
                          static_cast<unsigned>(line.source), name);
            ctx.error("FORBIDDEN_SOURCE");
            return;
        }

        const SysCmdSpec *spec = nullptr;
        for (uint8_t i = 0; i < group->cmd_count; ++i)
            if (strcmp(group->cmds[i].verb, head.verb) == 0)
                spec = &group->cmds[i];
        if (spec == nullptr)
        {
            ctx.error("UNKNOWN_VERB");
            return;
        }

        if (!PrepareArgs(ctx, *spec, head))
            return;

        if (spec->flags & CMD_LANG_LOCKED)
        {
            const SystemLang_t lang = s_args.choice(0) == 0 ? LANG_ZH : LANG_EN;
            if (!TerminalLang::Accepts(lang))
            {
                ctx.error("LANG_LOCKED", TerminalLang::BUILD_CODE);
                return;
            }
        }

        if (spec->stream)
        {
            StartStream(line.source, head.id, name, group, spec, false);
            return;
        }
        if (spec->handler)
            spec->handler(ctx, s_args);
        if (!ctx.acked())
            ctx.ok("DONE");
    }

    /** SYS.SYNC：带范围时只同步该组，不带时遍历全部同步组；最终 ACK 由列表流在结束时发送。 */
    static void SysSync(SysCmdCtx &ctx, const SysCmdArgs &args)
    {
        if (args.has(0))
        {
            for (uint8_t i = 0; i < s_group_count; ++i)
            {
                if (strcmp(s_groups[i]->code, args.str(0)) != 0)
                    continue;
                if ((s_groups[i]->sources & static_cast<uint8_t>(ctx.source_)) == 0)
                {
                    ctx.error("FORBIDDEN_SOURCE");
                    return;
                }
                const SysCmdSpec *spec = FindSyncSpec(s_groups[i]);
                if (spec == nullptr)
                    break;
                Serial.printf("[蓝牙同步] 开始同步：%s。\n", s_groups[i]->code);
                StartSyncFlash();
                StartStream(ctx.source_, ctx.id_, ctx.name_, s_groups[i], spec, false);
                ctx.acked_ = true;
                return;
            }
            ctx.error("UNKNOWN_GROUP", args.string(0));
            return;
        }
        Serial.println("[蓝牙同步] 开始全量同步。");
        StartSyncFlash();
        StartStream(ctx.source_, ctx.id_, ctx.name_, nullptr, nullptr, true);
        ctx.acked_ = true;
    }
};

void SysCmdCtx::ack(const SysOpResult &result)
{
    if (acked_)
        return;
    acked_ = true;
    EmitAck(source_, id_, name_, result);
}

bool SysCmdCtx::data(const JsonDocument &document)
{
    if (acked_)
        return false;
    return EmitData(source_, id_, name_, document);
}

bool SysCmdCtx::sendChunkedBytes(const uint8_t *bytes, size_t length, JsonDocument &meta)
{
    if (acked_)
        return false;
    if (length > PrescriptConst::XFER_MAX_EXPORT_BYTES)
    {
        error("TOO_LARGE");
        return false;
    }
    if (length > 0 && bytes == nullptr)
    {
        error("INVALID_ARGUMENT");
        return false;
    }
    const size_t chunks = length == 0 ? 0 : (length + PrescriptConst::XFER_CHUNK_MAX_BYTES - 1) / PrescriptConst::XFER_CHUNK_MAX_BYTES;
    const uint32_t crc = SysCommand_Crc32(bytes, length);
    char crc_hex[9];
    snprintf(crc_hex, sizeof(crc_hex), "%08lx", static_cast<unsigned long>(crc));

    meta["meta"] = true;
    meta["size"] = length;
    meta["crc32"] = crc_hex;
    meta["chunks"] = chunks;
    if (!data(meta))
    {
        ack(SysOpResult::Error("OUT_OF_MEMORY"));
        return false;
    }

    char b64[((PrescriptConst::XFER_CHUNK_MAX_BYTES + 2) / 3) * 4 + 1];
    for (size_t seq = 0; seq < chunks; ++seq)
    {
        const size_t offset = seq * PrescriptConst::XFER_CHUNK_MAX_BYTES;
        const size_t remaining = length - offset;
        const size_t take = remaining < PrescriptConst::XFER_CHUNK_MAX_BYTES ? remaining : PrescriptConst::XFER_CHUNK_MAX_BYTES;
        if (EncodeBase64(bytes + offset, take, b64, sizeof(b64)) == 0)
        {
            FailReply("OUT_OF_MEMORY");
            ack(SysOpResult::Error("OUT_OF_MEMORY"));
            return false;
        }
        JsonDocument chunk_doc(SysPsramJsonAllocator::Instance());
        chunk_doc["seq"] = seq;
        chunk_doc["b64"] = b64;
        if (!data(chunk_doc))
        {
            ack(SysOpResult::Error("OUT_OF_MEMORY"));
            return false;
        }
    }
    ok("END", String(static_cast<unsigned long>(chunks)));
    return true;
}

// ===== 【蓝牙命令区】SYS 系统 & XFER 分段传输 =====

// SYS.INFO：协议版本、语言状态、已注册的组及其版本，以及大对象传输边界。
static void Cmd_SysInfo(SysCmdCtx &ctx, const SysCmdArgs &)
{
    JsonDocument document(SysPsramJsonAllocator::Instance());
    document["proto"] = kProtocolVersion;
    document["lang"] = TerminalLang::Code(appManager.getLanguage());
    document["lang_mode"] = TerminalLang::LOCKED ? "LOCKED" : "RUNTIME";
    document["build_lang"] = TerminalLang::BUILD_CODE;
    JsonArray groups = document["groups"].to<JsonArray>();
    for (uint8_t i = 0; i < s_group_count; ++i)
    {
        JsonObject item = groups.add<JsonObject>();
        item["code"] = s_groups[i]->code;
        item["ver"] = s_groups[i]->version;
    }
    JsonObject limits = document["limits"].to<JsonObject>();
    limits["cmd_line_bytes"] = PrescriptConst::CMD_LINE_MAX - 1;
    limits["text_bytes"] = PrescriptConst::PRESCRIPT_TEXT_MAX_BYTES;
    limits["title_bytes"] = PrescriptConst::PUSH_TITLE_MAX_BYTES;
    limits["xfer_upload_bytes"] = PrescriptConst::XFER_MAX_UPLOAD_BYTES;
    limits["xfer_export_bytes"] = PrescriptConst::XFER_MAX_EXPORT_BYTES;
    limits["xfer_chunk_bytes"] = PrescriptConst::XFER_CHUNK_MAX_BYTES;
    limits["xfer_timeout_ms"] = PrescriptConst::XFER_TIMEOUT_MS;
    ctx.data(document);
    ctx.ok("OK");
}

// SYS.SYNC[:组码]：逐组输出列表流，最后一条 ACK 的细节是总条数。
// 需要读取请求编号并把最终 ACK 交给列表流发送，所以实现放在框架友元里。
static void Cmd_SysSync(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    SysCommandFramework::SysSync(ctx, args);
}

static void Cmd_XferBegin(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    SysCommandFramework::XferBegin(ctx, args);
}

static void Cmd_XferData(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    SysCommandFramework::XferData(ctx, args);
}

static void Cmd_XferCommit(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    SysCommandFramework::XferCommit(ctx, args);
}

static void Cmd_XferAbort(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    SysCommandFramework::XferAbort(ctx, args);
}

static const SysCmdArgSpec kSysSyncArgs[] = {
    SYS_ARG_STR("scope", 0, 11, ARG_TRIM | ARG_OPTIONAL),
};

static const SysCmdSpec kSysCmds[] = {
    {"INFO", nullptr, 0, 0, Cmd_SysInfo, nullptr},
    {"SYNC", kSysSyncArgs, SYS_COUNT_OF(kSysSyncArgs), 0, Cmd_SysSync, nullptr},
};

static const SysCmdGroup kSysGroup = {"SYS", 2, SRC_ALL, kSysCmds, SYS_COUNT_OF(kSysCmds)};

static const SysCmdArgSpec kXferDataArgs[] = {
    SYS_ARG_INT("tid", 1, INT32_MAX),
    SYS_ARG_INT("offset", 0, static_cast<int32_t>(PrescriptConst::XFER_MAX_UPLOAD_BYTES)),
    SYS_ARG_REST("data", 1, 0, ARG_TRIM),
};

static const SysCmdArgSpec kXferTidArgs[] = {
    SYS_ARG_INT("tid", 1, INT32_MAX),
};

static const SysCmdSpec kXferCmds[] = {
    {"BEGIN", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_XferBegin, nullptr},
    {"DATA", kXferDataArgs, SYS_COUNT_OF(kXferDataArgs), 0, Cmd_XferData, nullptr},
    {"COMMIT", kXferTidArgs, SYS_COUNT_OF(kXferTidArgs), 0, Cmd_XferCommit, nullptr},
    {"ABORT", kXferTidArgs, SYS_COUNT_OF(kXferTidArgs), 0, Cmd_XferAbort, nullptr},
};

static const SysCmdGroup kXferGroup = {"XFER", 1, SRC_BLE | SRC_SERIAL, kXferCmds, SYS_COUNT_OF(kXferCmds)};

// ===== 【蓝牙命令区结束】 =====

void SysCommand_Init()
{
    SysCommand_RegisterGroup(&kSysGroup);
    SysCommand_RegisterGroup(&kXferGroup);
}

bool SysCommand_RegisterGroup(const SysCmdGroup *group)
{
    if (group == nullptr || group->code == nullptr || group->cmds == nullptr || group->cmd_count == 0)
    {
        Serial.println("[指令框架] 注册失败：命令组结构不完整。");
        return false;
    }
    for (uint8_t i = 0; i < s_group_count; ++i)
    {
        if (strcmp(s_groups[i]->code, group->code) == 0)
        {
            Serial.printf("[指令框架] 注册失败：组码 %s 已存在。\n", group->code);
            return false;
        }
    }
    if (s_group_count >= PrescriptConst::MAX_CMD_GROUPS)
    {
        Serial.printf("[指令框架] 注册失败：组数已达上限，%s 未注册。\n", group->code);
        return false;
    }
    for (uint8_t i = 0; i < group->cmd_count; ++i)
    {
        const SysCmdSpec &spec = group->cmds[i];
        const bool bad_json_spec = ((spec.flags & CMD_JSON_PAYLOAD) != 0 && (spec.arg_count != 0 || spec.handler == nullptr)) ||
                                   ((spec.flags & CMD_ALLOW_XFER) != 0 && (spec.flags & CMD_JSON_PAYLOAD) == 0);
        if (spec.arg_count > PrescriptConst::MAX_CMD_ARGS || (spec.handler == nullptr) == (spec.stream == nullptr) || bad_json_spec)
        {
            Serial.printf("[指令框架] 注册失败：%s.%s 的参数数量或处理函数不合法。\n", group->code, spec.verb);
            return false;
        }
    }
    // 先写指针再增加计数，NFC 任务并发读取时只会看到完整的条目。
    s_groups[s_group_count] = group;
    s_group_count = s_group_count + 1;
    Serial.printf("[指令框架] 已注册命令组 %s（%u 条命令）。\n", group->code, static_cast<unsigned>(group->cmd_count));
    return true;
}

void SysCommand_Update()
{
    MaintainXfer();

    // 1. 串口调试来源：把已到达的字节拼成行放入同一个命令队列。
    uint8_t serial_bytes[64];
    int available = Serial.available();
    while (available > 0)
    {
        const int chunk = available < static_cast<int>(sizeof(serial_bytes)) ? available : static_cast<int>(sizeof(serial_bytes));
        const int read = Serial.readBytes(serial_bytes, chunk);
        if (read <= 0)
            break;
        s_serial_assembler.feed(serial_bytes, static_cast<size_t>(read));
        available -= read;
    }

    if (s_reply.active)
    {
        UpdateReply();
        return; // 本轮已推进回包，即使刚发完也留到下一轮再执行新请求，保持每轮 DAT 上限。
    }

    // 拒收通知也要等 ACK 入发送环后才取下一条，不能因拥塞从通知队列取出后丢失。
    SysCmdRejectNotice notice;
    if (SysCmdQueue_PopReject(notice))
    {
        if (notice.source == SysCmdSource::Ble &&
            (!SysBLE_IsLinkReady() || notice.session != SysBLE_GetSession()))
            return;
        BeginReply(notice.source, notice.session);
        char name[28];
        char id[9];
        SysProtocol_ExtractReplyTarget(notice.head, name, sizeof(name), id, sizeof(id));
        EmitAck(notice.source, id, name,
                SysOpResult::Error(notice.reason == SysCmdReject::Busy ? "BUSY" : "TOO_LONG"));
        UpdateReply();
        return;
    }
    if (SysCmdQueue_Pop(s_line))
    {
        if (s_line.source == SysCmdSource::Ble &&
            (!SysBLE_IsLinkReady() || s_line.session != SysBLE_GetSession()))
            return;
        BeginReply(s_line.source, s_line.session);
        SysCommandFramework::Execute(s_line);
        UpdateReply();
    }
}

void SysCommand_Event(const char *name, const JsonDocument &payload)
{
    if (name == nullptr || !SysBLE_IsLinkReady())
        return;
    String json;
    serializeJson(payload, json);
    String line = "EVT:";
    line += name;
    line += ':';
    line += json;
    line += '\n';
    EmitLine(SysCmdSource::Ble, line.c_str(), line.length(), SysBLE_GetSession());
}

void SysCommand_NotifyChanged(const char *group)
{
    if (group == nullptr || *group == '\0')
        return;

    char event_name[24] = {};
    snprintf(event_name, sizeof(event_name), "%s.CHANGED", group);
    JsonDocument payload;
    payload["scope"] = group;
    SysCommand_Event(event_name, payload);
}

int SysCommand_FindLineStart(const char *text, size_t length)
{
    if (text == nullptr)
        return -1;
    int earliest = -1;
    const uint8_t count = s_group_count;
    for (uint8_t g = 0; g < count; ++g)
    {
        const char *code = s_groups[g]->code;
        const size_t code_length = strlen(code);
        for (size_t i = 0; i + code_length < length; ++i)
        {
            if (earliest >= 0 && static_cast<int>(i) >= earliest)
                break;
            if (text[i + code_length] == '.' && strncmp(text + i, code, code_length) == 0)
            {
                earliest = static_cast<int>(i);
                break;
            }
        }
    }
    return earliest;
}

uint32_t SysCommand_Crc32(const uint8_t *data, size_t length)
{
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < length; ++i)
    {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320UL) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFUL;
}

bool SysCommand_TakeSyncFlash(uint8_t *intensity)
{
    if (intensity == nullptr || s_flash_intensity < 0)
        return false;

    const uint32_t now = millis();
    if (now - s_flash_last_ms < 15)
        return false;

    s_flash_last_ms = now;
    *intensity = static_cast<uint8_t>(s_flash_intensity);
    s_flash_intensity -= 20;
    return true;
}
