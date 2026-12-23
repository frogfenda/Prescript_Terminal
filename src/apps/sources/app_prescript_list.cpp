// 文件：src/apps/app_prescript_list.cpp
/*
【模块职责】指令档案 App。

本文件负责：
1. 显示当前语言的指令库文本；
2. 用旋钮在“当前指令内部滚动”和“上一条/下一条指令”之间连续切换；
3. 提供二次确认删除流程；
4. 提供 PRE 组蓝牙命令（文件末尾【蓝牙命令区】），增删文本后写回 LittleFS。

大屏适配说明：
- 旧版本按 284×76 写死 3~4 行显示、固定 40px 滚动条；
- 当前版本按 HAL_Get_Screen_Width/Height 和当前字体行高计算可见行数、正文宽度和滚动条；
- 删除交互改为“短按进入确认 → 短按继续删除 → 长按取消删除”，与用户当前交互约定一致。
*/
#include "sys/resources/sys_ordinary_prescripts.h"
#include "sys/resources/sys_specials.h"
#include "sys/resources/sys_oracle.h"
#include "sys/app_base.h"
#include "sys/app_manager.h"
#include "sys/resources/sys_prescript.h"
#include "sys/sys_config.h"
#include "sys/sys_command_result.h"
#include "sys/sys_command_registry.h"
#include "sys/sys_psram_json.h"
#include "lang/terminal_lang.h"
#include "lang/ui_strings.h"
#include "hal/hal.h"
#include "ui/ui_theme.h"
#include "ui/ui_frame.h"
#include <esp_heap_caps.h>

static void Prescript_RegisterCommands();
static void EmitLibChanged(const char *kind, SystemLang_t lang, const PrescriptId &library_id,
                           uint32_t revision, const char *op, const PrescriptId *item_id);

class AppPrescriptList : public AppBase
{
private:
    size_t count() const { return SysOrdinaryPrescripts::Count(appManager.getLanguage()); }
    const PrescriptContent *current() const { return SysOrdinaryPrescripts::At(appManager.getLanguage(), current_idx); }

    int current_idx = 0;
    int m_scroll_offset = 0;
    bool m_is_deleting = false;
    bool m_delete_failed = false;
    bool m_delete_in_use = false;
    PrescriptId m_displayed_id, m_delete_id;

    // 大屏下每行可容纳更多字符，因此单行缓存从 128 增加到 192。
    // 按需在进入档案页时分配到 PSRAM、退出即释放，避免常驻 7.6 KiB 内部 DRAM。
    static const int MAX_LINES = 40;
    static const int LINE_BUF_LEN = 192;
    char (*m_lines)[LINE_BUF_LEN] = nullptr;
    int m_actual_lines = 0;

    bool ensureLineBuffer()
    {
        if (m_lines)
            return true;
        m_lines = reinterpret_cast<char (*)[LINE_BUF_LEN]>(
            heap_caps_calloc_prefer(MAX_LINES, LINE_BUF_LEN, 2,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT));
        return m_lines != nullptr;
    }

    void releaseLineBuffer()
    {
        if (m_lines)
        {
            heap_caps_free(m_lines);
            m_lines = nullptr;
        }
        m_actual_lines = 0;
    }

    int get_utf8_char_len(char c)
    {
        unsigned char uc = (unsigned char)c;
        if ((uc & 0x80) == 0) return 1;
        if ((uc & 0xE0) == 0xC0) return 2;
        if ((uc & 0xF0) == 0xE0) return 3;
        if ((uc & 0xF8) == 0xF0) return 4;
        return 1;
    }

    int bodyRowHeight() const
    {
        return HAL_Get_Font_Line_Height(HAL_FONT_BODY) + 2;
    }

    int bottomHintY() const
    {
        return HAL_Get_Screen_Height() - HAL_Get_Font_Line_Height(HAL_FONT_SMALL) - 5;
    }

    int contentTopY() const
    {
        return HAL_Get_Font_Line_Height(HAL_FONT_SMALL) + 13;
    }

    int visibleLineCount() const
    {
        int available_h = bottomHintY() - contentTopY() - 8;
        int count = available_h / bodyRowHeight();
        return max(1, count);
    }

    int contentMaxWidth() const
    {
        int sw = HAL_Get_Screen_Width();
        int margin = max(22, sw / 16);
        int scroll_reserved = 14;
        return sw - margin * 2 - scroll_reserved;
    }

    void pushFormattedLine(const String& line)
    {
        if (!m_lines || m_actual_lines >= MAX_LINES)
            return;

        String safe = line;
        safe.trim();
        safe.toCharArray(m_lines[m_actual_lines], LINE_BUF_LEN);
        m_actual_lines++;
    }

    /**
     * 按当前字体真实像素宽度给当前指令换行。
     *
     * 旧版本按“中文 2、英文 1”的字符宽度估算，适配旧屏还可以，换成自定义字体后会不准。
     * 当前实现每次追加 UTF-8 字符前用 HAL_Get_Text_Width() 测量候选行宽，
     * 因此字体、字号或屏幕宽度变化后，换行会自动跟随。
     */
    void FormatCurrent()
    {
        m_actual_lines = 0;
        m_displayed_id = PrescriptId{};

        if (count() == 0 || !ensureLineBuffer())
            return;

        // 远端删除会改变数量/下标；只同步借用当前记录，确认删除始终使用进入确认时的UUID。
        if (current_idx < 0) current_idx = 0;
        if (current_idx >= (int)count()) current_idx = (int)count() - 1;
        const auto *item = current(); if (!item) return;
        m_displayed_id = item->id;
        const String text = item->text.c_str();
        const int max_px = contentMaxWidth();
        String line = "";

        for (int i = 0; i < (int)text.length() && m_actual_lines < MAX_LINES;)
        {
            if (text[i] == '\n')
            {
                pushFormattedLine(line);
                line = "";
                i++;
                continue;
            }

            int clen = get_utf8_char_len(text[i]);
            String token = text.substring(i, i + clen);
            String candidate = line + token;

            if (line.length() > 0 && HAL_Get_Text_Width(candidate.c_str()) > max_px)
            {
                pushFormattedLine(line);
                line = token;
            }
            else
            {
                line = candidate;
            }

            i += clen;
        }

        if (line.length() > 0 && m_actual_lines < MAX_LINES)
        {
            pushFormattedLine(line);
        }
    }

    void drawSmallText(int x, int y, const char* text, uint16_t color = TFT_DARKGREY)
    {
        HAL_Screen_ShowLine_Font(x, y, text, HAL_FONT_SMALL, color);
    }

    void drawCenteredSmall(int y, const char* text, uint16_t color = TFT_DARKGREY)
    {
        int sw = HAL_Get_Screen_Width();
        int x = (sw - HAL_Get_Text_Width_Font(text, HAL_FONT_SMALL)) / 2;
        drawSmallText(x, y, text, color);
    }

    void drawBottomHints(const char* left, const char* right, uint16_t color = TFT_DARKGREY)
    {
        int sw = HAL_Get_Screen_Width();
        int y = bottomHintY();
        drawSmallText(8, y, left, color);
        int rw = HAL_Get_Text_Width_Font(right, HAL_FONT_SMALL);
        drawSmallText(sw - rw - 8, y, right, color);
    }

    void drawDeleteConfirm()
    {
        SystemLang_t lang = appManager.getLanguage();
        UIFrame::DrawDangerConfirm(UIStrings::ArchiveDeleteTitle(lang), "", UIStrings::DeleteUserHint(lang));
    }

    void drawArchiveEmpty()
    {
        SystemLang_t lang = appManager.getLanguage();
        int sw = HAL_Get_Screen_Width();
        int sh = HAL_Get_Screen_Height();

        const char *empty_str = UIStrings::ArchiveEmpty(lang);
        int ew = HAL_Get_Text_Width(empty_str);
        HAL_Screen_ShowLine_Font((sw - ew) / 2,
                                 (sh - HAL_Get_Font_Line_Height(HAL_FONT_BODY)) / 2,
                                 empty_str,
                                 HAL_FONT_BODY,
                                 TFT_CYAN);
    }

    void drawUI()
    {
        HAL_Sprite_Clear();
        int sw = HAL_Get_Screen_Width();
        int sh = HAL_Get_Screen_Height();
        SystemLang_t lang = appManager.getLanguage();

        if (count() == 0)
        {
            drawArchiveEmpty();
            drawBottomHints(UIStrings::ClickBackHint(lang), UIStrings::HoldBackHint(lang));
            HAL_Screen_Update();
            return;
        }

        // 顶部显示当前页码。它使用小字体，不抢正文空间。
        char page_buf[40];
        snprintf(page_buf, sizeof(page_buf), "%d / %d", current_idx + 1, (int)count());
        drawCenteredSmall(5, page_buf, TFT_DARKGREY);

        int max_vis = visibleLineCount();
        int draw_count = min(max_vis, m_actual_lines - m_scroll_offset);
        if (draw_count < 0)
            draw_count = 0;

        int row_h = bodyRowHeight();
        int content_top = contentTopY();
        int content_h = max_vis * row_h;
        int start_y = content_top + max(0, (bottomHintY() - content_top - content_h - 8) / 2);

        for (int i = 0; i < draw_count; i++)
        {
            int line_idx = m_scroll_offset + i;
            if (m_lines && line_idx < m_actual_lines)
            {
                int line_w = HAL_Get_Text_Width(m_lines[line_idx]);
                int x = (sw - line_w) / 2;
                if (x < 16) x = 16;

                HAL_Screen_ShowLine_Font(x, start_y + i * row_h, m_lines[line_idx], HAL_FONT_BODY, TFT_CYAN);
            }
        }

        // 右侧滚动条根据正文区域高度计算，显示当前指令内部滚动位置。
        if (m_actual_lines > max_vis)
        {
            int max_offset = m_actual_lines - max_vis;
            int track_y = contentTopY();
            int track_h = bottomHintY() - track_y - 8;
            int bar_h = max(8, track_h * max_vis / m_actual_lines);
            int bar_y = track_y + (track_h - bar_h) * m_scroll_offset / max_offset;
            HAL_Fill_Rect(sw - 8, track_y, 1, track_h, TFT_DARKGREY);
            HAL_Fill_Rect(sw - 10, bar_y, 4, bar_h, TFT_CYAN);
        }

        if (m_delete_failed)
        {
            UIFrame::DrawDialog(UIStrings::ArchiveDeleteFailed(lang),
                m_delete_in_use ? UIStrings::ArchiveRecordInUse(lang) : UIStrings::PrescriptRetryLater(lang),
                UIStrings::ClickBackHint(lang), TFT_RED);
        }
        else if (m_is_deleting)
        {
            drawDeleteConfirm();
        }
        else
        {
            drawBottomHints(UIStrings::ClickDeleteHint(lang),
                            UIStrings::HoldExitHint(lang));
        }

        HAL_Screen_Update();
    }

    void deleteCurrentRecord()
    {
        if (count() == 0)
            return;

        HAL_Sprite_Clear();
        const char* wipe_msg = UIStrings::PurgingRecord(appManager.getLanguage());
        int x = (HAL_Get_Screen_Width() - HAL_Get_Text_Width(wipe_msg)) / 2;
        int y = (HAL_Get_Screen_Height() - HAL_Get_Font_Line_Height(HAL_FONT_BODY)) / 2;
        HAL_Screen_ShowLine_Font(x, y, wipe_msg, HAL_FONT_BODY, TFT_RED);
        HAL_Screen_Update();

        SYS_SOUND_GLITCH();
        delay(220);

        const SystemLang_t lang = appManager.getLanguage();
        const PrescriptId deleted_id = m_delete_id;
        const auto result = SysOrdinaryPrescripts::Delete(lang, deleted_id);
        if (result.ok())
            EmitLibChanged("ordinary", lang, SysOrdinaryPrescripts::LibraryId(lang),
                           SysOrdinaryPrescripts::Revision(lang), "delete", &deleted_id);
        else
            Serial.printf("[指令档案] 删除未提交：%s。\n", result.code);
        m_delete_failed = !result.ok();
        m_delete_in_use = !strcmp(result.code, "IN_USE");

        if (count() == 0)
        {
            current_idx = 0;
            m_scroll_offset = 0;
            m_is_deleting = false;
            m_actual_lines = 0;
            drawUI();
            return;
        }

        if (current_idx >= (int)count())
            current_idx = (int)count() - 1;
        if (current_idx < 0)
            current_idx = 0;

        m_is_deleting = false;
        m_scroll_offset = 0;
        FormatCurrent();
        drawUI();
    }

public:
    void onCreate() override
    {
        current_idx = 0;
        m_scroll_offset = 0;
        m_is_deleting = false;
        m_delete_failed = false;
        FormatCurrent();
        drawUI();
    }

    void onResume() override { m_is_deleting = false; m_delete_failed = false; FormatCurrent(); drawUI(); }
    void onLoop() override {}

    void onKnob(int delta) override
    {
        if (count() == 0)
            return;

        // 删除确认状态下不响应旋钮，避免用户误转导致删除对象变化。
        if (m_is_deleting)
            return;

        m_scroll_offset += delta;
        int max_vis = visibleLineCount();
        int max_offset = (m_actual_lines > max_vis) ? (m_actual_lines - max_vis) : 0;

        if (m_scroll_offset < 0)
        {
            current_idx = (current_idx > 0) ? current_idx - 1 : (int)count() - 1;
            FormatCurrent();
            max_offset = (m_actual_lines > max_vis) ? (m_actual_lines - max_vis) : 0;
            m_scroll_offset = max_offset;
        }
        else if (m_scroll_offset > max_offset)
        {
            current_idx = (current_idx < (int)count() - 1) ? current_idx + 1 : 0;
            FormatCurrent();
            m_scroll_offset = 0;
        }

        SYS_SOUND_NAV();
        drawUI();
    }

    void onKeyShort() override
    {
        if (m_delete_failed) {
            m_delete_failed = false; m_is_deleting = false;
            FormatCurrent(); drawUI(); return;
        }
        if (count() == 0)
        {
            appManager.popApp();
            return;
        }

        if (m_is_deleting)
        {
            // 新交互：短按进入确认后，再短按才真正删除。
            deleteCurrentRecord();
            return;
        }

        SYS_SOUND_NAV();
        m_delete_id = m_displayed_id;
        m_is_deleting = true;
        drawUI();
    }

    void onKeyLong() override
    {
        if (m_is_deleting)
        {
            // 新交互：确认界面长按取消删除，不退出档案页。
            m_is_deleting = false;
            SYS_SOUND_NAV();
            drawUI();
            return;
        }

        SYS_SOUND_NAV();
        appManager.popApp();
    }

    void onDestroy() override
    {
        releaseLineBuffer();
    }

    void onSystemInit() override
    {
        Prescript_RegisterCommands();
        appManager.registerBackgroundApp(this);
    }
};

AppPrescriptList instancePrescriptList;
AppBase *appPrescriptList = &instancePrescriptList;

// ===== 【蓝牙命令区】LIB 指令库管理 =====
// 统一管理 ordinary / special / oracle 三类独立库（LIB 组 v1），替代已移除的 PRE 组。
// 仅做协议参数校验 → 业务库调用 → 回包与 LIB.CHANGED 事件发布。

enum class LibKind : uint8_t
{
    Ordinary = 0,
    Special = 1,
    Oracle = 2,
};

static const char *LibKindName(LibKind kind)
{
    switch (kind)
    {
    case LibKind::Ordinary: return "ordinary";
    case LibKind::Special: return "special";
    case LibKind::Oracle: return "oracle";
    }
    return "ordinary";
}

static void EmitLibChanged(const char *kind, SystemLang_t lang, const PrescriptId &library_id,
                           uint32_t revision, const char *op, const PrescriptId *item_id)
{
    JsonDocument event(SysPsramJsonAllocator::Instance());
    event["kind"] = kind;
    event["lang"] = TerminalLang::Code(lang);
    event["library_id"] = library_id.empty() ? String("") : library_id.string();
    event["revision"] = revision;
    event["op"] = op;
    event["id"] = (item_id && !item_id->empty()) ? item_id->string() : String("");
    if (!event.overflowed())
        SysCommand_Event("LIB.CHANGED", event);
}

static bool LibParsePayload(SysCmdCtx &ctx, const SysCmdArgs &args, JsonDocument &doc)
{
    const auto err = deserializeJson(doc, args.jsonPayload(), args.jsonLength());
    if (err == DeserializationError::NoMemory || doc.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return false;
    }
    if (err || !doc.is<JsonObject>())
    {
        ctx.error("ARG_FORMAT", "payload");
        return false;
    }
    return true;
}

static bool LibParseKind(SysCmdCtx &ctx, JsonVariantConst val, bool required, bool &has_out, LibKind &out)
{
    has_out = false;
    if (val.isUnbound() || val.isNull())
    {
        if (required)
        {
            ctx.error("ARG_MISSING", "kind");
            return false;
        }
        return true;
    }
    if (!val.is<const char *>())
    {
        ctx.error("ARG_FORMAT", "kind");
        return false;
    }
    const char *s = val.as<const char *>();
    if (strcmp(s, "ordinary") == 0) out = LibKind::Ordinary;
    else if (strcmp(s, "special") == 0) out = LibKind::Special;
    else if (strcmp(s, "oracle") == 0) out = LibKind::Oracle;
    else
    {
        ctx.error("UNSUPPORTED_KIND", s);
        return false;
    }
    has_out = true;
    return true;
}

static bool LibParseLang(SysCmdCtx &ctx, JsonVariantConst val, bool required, bool check_lock,
                         bool &has_out, SystemLang_t &out)
{
    has_out = false;
    if (val.isUnbound() || val.isNull())
    {
        if (required)
        {
            ctx.error("ARG_MISSING", "lang");
            return false;
        }
        return true;
    }
    if (!val.is<const char *>())
    {
        ctx.error("ARG_FORMAT", "lang");
        return false;
    }
    const char *s = val.as<const char *>();
    if (strcmp(s, "ZH") == 0) out = LANG_ZH;
    else if (strcmp(s, "EN") == 0) out = LANG_EN;
    else
    {
        ctx.error("ARG_RANGE", "lang");
        return false;
    }
    if (check_lock && !TerminalLang::Accepts(out))
    {
        ctx.error("LANG_LOCKED", TerminalLang::Code(TerminalLang::DEFAULT_LANG));
        return false;
    }
    has_out = true;
    return true;
}

static bool LibParseUuid(SysCmdCtx &ctx, JsonVariantConst val, PrescriptId &out)
{
    if (val.isUnbound() || val.isNull())
    {
        ctx.error("ARG_MISSING", "id");
        return false;
    }
    if (!val.is<const char *>() || !out.parse(val.as<const char *>()))
    {
        ctx.error("ARG_FORMAT", "id");
        return false;
    }
    return true;
}

static bool LibParseExpectedRevision(SysCmdCtx &ctx, JsonVariantConst val, bool required,
                                     bool &has_out, uint32_t &out)
{
    has_out = false;
    out = 0;
    if (val.isUnbound() || val.isNull())
    {
        if (required)
        {
            ctx.error("ARG_MISSING", "expected_revision");
            return false;
        }
        return true;
    }
    if (!val.is<int64_t>())
    {
        ctx.error("ARG_FORMAT", "expected_revision");
        return false;
    }
    const int64_t raw = val.as<int64_t>();
    if (raw < 0 || raw > static_cast<int64_t>(UINT32_MAX))
    {
        ctx.error("ARG_RANGE", "expected_revision");
        return false;
    }
    has_out = true;
    out = static_cast<uint32_t>(raw);
    return true;
}

struct LibMetaSnapshot
{
    bool loaded = false;
    bool ready = false;
    PrescriptId library_id;
    uint32_t revision = 0;
    size_t count = 0;
};

static LibMetaSnapshot LibReadMeta(LibKind kind, SystemLang_t lang)
{
    LibMetaSnapshot snap;
    if (!TerminalLang::Accepts(lang))
        return snap;
    switch (kind)
    {
    case LibKind::Ordinary:
        snap.loaded = true;
        snap.ready = SysOrdinaryPrescripts::Ready(lang);
        snap.library_id = SysOrdinaryPrescripts::LibraryId(lang);
        snap.revision = SysOrdinaryPrescripts::Revision(lang);
        snap.count = SysOrdinaryPrescripts::Count(lang);
        break;
    case LibKind::Special:
        snap.loaded = sysSpecials.isLoaded(lang);
        snap.ready = sysSpecials.ready(lang);
        if (snap.ready)
        {
            snap.library_id = sysSpecials.libraryId();
            snap.revision = sysSpecials.revision();
            snap.count = sysSpecials.chainCount();
        }
        break;
    case LibKind::Oracle:
        snap.loaded = sysOracle.isLoaded(lang);
        snap.ready = sysOracle.ready(lang);
        if (snap.ready)
        {
            snap.library_id = sysOracle.libraryId();
            snap.revision = sysOracle.revision();
            snap.count = sysOracle.count();
        }
        break;
    }
    return snap;
}

static bool LibEnsureReady(SysCmdCtx &ctx, LibKind kind, SystemLang_t lang, LibMetaSnapshot &meta)
{
    meta = LibReadMeta(kind, lang);
    if (!meta.loaded)
    {
        ctx.error("LANG_NOT_LOADED");
        return false;
    }
    if (!meta.ready)
    {
        ctx.error("STORAGE_UNAVAILABLE");
        return false;
    }
    return true;
}

static const PrescriptContent *LibFindItem(LibKind kind, SystemLang_t lang, const PrescriptId &id)
{
    switch (kind)
    {
    case LibKind::Ordinary: return SysOrdinaryPrescripts::Find(lang, id);
    case LibKind::Special: return nullptr;
    case LibKind::Oracle: return sysOracle.ready(lang) ? sysOracle.find(id) : nullptr;
    }
    return nullptr;
}

static const PrescriptContent *LibItemAt(LibKind kind, SystemLang_t lang, size_t index)
{
    switch (kind)
    {
    case LibKind::Ordinary: return SysOrdinaryPrescripts::At(lang, index);
    case LibKind::Special: return nullptr;
    case LibKind::Oracle: return sysOracle.ready(lang) ? sysOracle.at(index) : nullptr;
    }
    return nullptr;
}

// LIB.INFO：查询全部或指定 kind/lang 的独立库元数据。
static void Cmd_LibInfo(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    bool has_kind = false;
    bool has_lang = false;
    LibKind filter_kind = LibKind::Ordinary;
    SystemLang_t filter_lang = LANG_ZH;

    if (args.hasJsonPayload())
    {
        JsonDocument req(SysPsramJsonAllocator::Instance());
        if (!LibParsePayload(ctx, args, req))
            return;
        if (!LibParseKind(ctx, req["kind"], false, has_kind, filter_kind))
            return;
        if (!LibParseLang(ctx, req["lang"], false, false, has_lang, filter_lang))
            return;
    }

    const LibKind kinds[] = {LibKind::Ordinary, LibKind::Special, LibKind::Oracle};
    const SystemLang_t langs[] = {LANG_ZH, LANG_EN};
    uint32_t emitted = 0;

    for (LibKind k : kinds)
    {
        if (has_kind && k != filter_kind)
            continue;
        for (SystemLang_t l : langs)
        {
            if (has_lang && l != filter_lang)
                continue;
            const LibMetaSnapshot meta = LibReadMeta(k, l);
            JsonDocument row(SysPsramJsonAllocator::Instance());
            row["kind"] = LibKindName(k);
            row["lang"] = TerminalLang::Code(l);
            row["ready"] = meta.ready;
            row["loaded"] = meta.loaded;
            row["library_id"] = meta.library_id.empty() ? String("") : meta.library_id.string();
            row["revision"] = meta.revision;
            row["count"] = static_cast<uint32_t>(meta.count);
            row["schema_version"] = (k == LibKind::Special) ? 3 : 2;
            if (row.overflowed())
            {
                ctx.error("OUT_OF_MEMORY");
                return;
            }
            if (!ctx.data(row))
                return;
            ++emitted;
        }
    }
    ctx.ok("END", String(static_cast<unsigned long>(emitted)));
}

// LIB.LIST：按 offset/limit + expected_revision 分页读取内容列表，末尾附 meta 汇总行（special 请改用 SPC.LIST/SPC.GET）。
static void Cmd_LibList(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!LibParsePayload(ctx, args, req))
        return;

    bool has_kind = false, has_lang = false, has_rev = false;
    LibKind kind = LibKind::Ordinary;
    SystemLang_t lang = LANG_ZH;
    uint32_t expected_rev = 0;
    if (!LibParseKind(ctx, req["kind"], true, has_kind, kind) ||
        !LibParseLang(ctx, req["lang"], true, true, has_lang, lang) ||
        !LibParseExpectedRevision(ctx, req["expected_revision"], false, has_rev, expected_rev))
        return;
    if (kind == LibKind::Special)
    {
        ctx.error("UNSUPPORTED_KIND", "special");
        return;
    }

    uint32_t offset = 0;
    const JsonVariantConst offset_val = req["offset"];
    if (!offset_val.isUnbound() && !offset_val.isNull())
    {
        if (!offset_val.is<int64_t>())
        {
            ctx.error("ARG_FORMAT", "offset");
            return;
        }
        const int64_t raw = offset_val.as<int64_t>();
        if (raw < 0 || raw > static_cast<int64_t>(UINT32_MAX))
        {
            ctx.error("ARG_RANGE", "offset");
            return;
        }
        offset = static_cast<uint32_t>(raw);
    }

    uint32_t limit = 20;
    const JsonVariantConst limit_val = req["limit"];
    if (!limit_val.isUnbound() && !limit_val.isNull())
    {
        if (!limit_val.is<int64_t>())
        {
            ctx.error("ARG_FORMAT", "limit");
            return;
        }
        const int64_t raw = limit_val.as<int64_t>();
        if (raw < 1 || raw > 50)
        {
            ctx.error("ARG_RANGE", "limit");
            return;
        }
        limit = static_cast<uint32_t>(raw);
    }

    LibMetaSnapshot meta;
    if (!LibEnsureReady(ctx, kind, lang, meta))
        return;
    if (has_rev && expected_rev != meta.revision)
    {
        ctx.error("REVISION_CONFLICT");
        return;
    }

    const size_t total = meta.count;
    const size_t start = offset < total ? static_cast<size_t>(offset) : total;
    const size_t end = (total - start > limit) ? (start + limit) : total;
    uint32_t returned = 0;
    for (size_t i = start; i < end; ++i)
    {
        const PrescriptContent *item = LibItemAt(kind, lang, i);
        if (!item)
            break;
        JsonDocument row(SysPsramJsonAllocator::Instance());
        SysPrescript::Encode(*item, row.to<JsonObject>());
        if (row.overflowed())
        {
            ctx.error("OUT_OF_MEMORY");
            return;
        }
        if (!ctx.data(row))
            return;
        ++returned;
    }

    JsonDocument summary(SysPsramJsonAllocator::Instance());
    summary["meta"] = true;
    summary["kind"] = LibKindName(kind);
    summary["lang"] = TerminalLang::Code(lang);
    summary["library_id"] = meta.library_id.string();
    summary["revision"] = meta.revision;
    summary["offset"] = offset;
    summary["returned"] = returned;
    summary["total"] = static_cast<uint32_t>(total);
    summary["has_more"] = (start + returned) < total;
    if (summary.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    if (!ctx.data(summary))
        return;
    ctx.ok("END", String(static_cast<unsigned long>(returned)));
}

// LIB.GET：按内容 UUID 查询单条规范化内容。
static void Cmd_LibGet(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!LibParsePayload(ctx, args, req))
        return;

    bool has_kind = false, has_lang = false;
    LibKind kind = LibKind::Ordinary;
    SystemLang_t lang = LANG_ZH;
    PrescriptId id;
    if (!LibParseKind(ctx, req["kind"], true, has_kind, kind) ||
        !LibParseLang(ctx, req["lang"], true, true, has_lang, lang) ||
        !LibParseUuid(ctx, req["id"], id))
        return;
    if (kind == LibKind::Special)
    {
        ctx.error("UNSUPPORTED_KIND", "special");
        return;
    }

    LibMetaSnapshot meta;
    if (!LibEnsureReady(ctx, kind, lang, meta))
        return;

    const PrescriptContent *item = LibFindItem(kind, lang, id);
    if (!item)
    {
        ctx.error("NOT_FOUND");
        return;
    }
    JsonDocument reply(SysPsramJsonAllocator::Instance());
    SysPrescript::Encode(*item, reply.to<JsonObject>());
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    if (!ctx.data(reply))
        return;
    ctx.ok("DONE");
}

// LIB.ADD：向指定库新增一条内容（支持客户端指定 UUID 或由设备生成 UUIDv4；special 请改用 SPC.STEP_ADD）。
static void Cmd_LibAdd(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!LibParsePayload(ctx, args, req))
        return;

    bool has_kind = false, has_lang = false, has_rev = false;
    LibKind kind = LibKind::Ordinary;
    SystemLang_t lang = LANG_ZH;
    uint32_t expected_rev = 0;
    if (!LibParseKind(ctx, req["kind"], true, has_kind, kind) ||
        !LibParseLang(ctx, req["lang"], true, true, has_lang, lang) ||
        !LibParseExpectedRevision(ctx, req["expected_revision"], false, has_rev, expected_rev))
        return;
    if (kind == LibKind::Special)
    {
        ctx.error("UNSUPPORTED_KIND", "special");
        return;
    }

    const JsonVariantConst item_val = req["item"];
    if (item_val.isUnbound() || item_val.isNull())
    {
        ctx.error("ARG_MISSING", "item");
        return;
    }
    if (!item_val.is<JsonObjectConst>())
    {
        ctx.error("ARG_FORMAT", "item");
        return;
    }

    LibMetaSnapshot meta;
    if (!LibEnsureReady(ctx, kind, lang, meta))
        return;

    PrescriptContent parsed;
    const auto decode_res = SysPrescript::DecodeNewContent(item_val.as<JsonObjectConst>(), true, parsed);
    if (!decode_res.ok())
    {
        ctx.ack(decode_res);
        return;
    }

    PrescriptContent saved;
    SysOpResult res = SysOpResult::Error("UNSUPPORTED_KIND");
    switch (kind)
    {
    case LibKind::Ordinary:
        res = SysOrdinaryPrescripts::AddContent(lang, parsed, has_rev, expected_rev, &saved);
        break;
    case LibKind::Special:
        res = SysOpResult::Error("UNSUPPORTED_KIND", "special");
        break;
    case LibKind::Oracle:
        res = sysOracle.addContent(lang, parsed, has_rev, expected_rev, &saved);
        break;
    }
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    const LibMetaSnapshot after = LibReadMeta(kind, lang);
    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["kind"] = LibKindName(kind);
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = after.library_id.string();
    reply["revision"] = after.revision;
    SysPrescript::Encode(saved, reply["item"].to<JsonObject>());
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitLibChanged(LibKindName(kind), lang, after.library_id, after.revision, "add", &saved.id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// LIB.UPDATE：按 PATCH 语义局部更新指定内容，返回规范化后的新记录与新版本号（special 请改用 SPC.STEP_UPDATE）。
static void Cmd_LibUpdate(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!LibParsePayload(ctx, args, req))
        return;

    bool has_kind = false, has_lang = false, has_rev = false;
    LibKind kind = LibKind::Ordinary;
    SystemLang_t lang = LANG_ZH;
    uint32_t expected_rev = 0;
    PrescriptId id;
    if (!LibParseKind(ctx, req["kind"], true, has_kind, kind) ||
        !LibParseLang(ctx, req["lang"], true, true, has_lang, lang) ||
        !LibParseUuid(ctx, req["id"], id) ||
        !LibParseExpectedRevision(ctx, req["expected_revision"], false, has_rev, expected_rev))
        return;
    if (kind == LibKind::Special)
    {
        ctx.error("UNSUPPORTED_KIND", "special");
        return;
    }

    const JsonVariantConst patch_val = req["patch"];
    if (patch_val.isUnbound() || patch_val.isNull())
    {
        ctx.error("ARG_MISSING", "patch");
        return;
    }
    if (!patch_val.is<JsonObjectConst>())
    {
        ctx.error("ARG_FORMAT", "patch");
        return;
    }

    LibMetaSnapshot meta;
    if (!LibEnsureReady(ctx, kind, lang, meta))
        return;
    if (has_rev && expected_rev != meta.revision)
    {
        ctx.error("REVISION_CONFLICT");
        return;
    }

    const PrescriptContent *existing = LibFindItem(kind, lang, id);
    if (!existing)
    {
        ctx.error("NOT_FOUND");
        return;
    }

    PrescriptContent updated;
    const auto patch_res = SysPrescript::ApplyPatch(*existing, patch_val.as<JsonObjectConst>(), updated);
    if (!patch_res.ok())
    {
        ctx.ack(patch_res);
        return;
    }

    SysOpResult res = SysOpResult::Error("UNSUPPORTED_KIND");
    switch (kind)
    {
    case LibKind::Ordinary:
        res = SysOrdinaryPrescripts::UpdateContent(lang, updated, has_rev, expected_rev);
        break;
    case LibKind::Special:
        res = SysOpResult::Error("UNSUPPORTED_KIND", "special");
        break;
    case LibKind::Oracle:
        res = sysOracle.updateContent(lang, updated, has_rev, expected_rev);
        break;
    }
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    const LibMetaSnapshot after = LibReadMeta(kind, lang);
    const PrescriptContent *stored = LibFindItem(kind, lang, id);
    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["kind"] = LibKindName(kind);
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = after.library_id.string();
    reply["revision"] = after.revision;
    if (stored)
        SysPrescript::Encode(*stored, reply["item"].to<JsonObject>());
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitLibChanged(LibKindName(kind), lang, after.library_id, after.revision, "update", &id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// LIB.DELETE：按 UUID 删除指定内容（special 请改用 SPC.CHAIN_DEL / SPC.STEP_DEL）。
static void Cmd_LibDelete(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!LibParsePayload(ctx, args, req))
        return;

    bool has_kind = false, has_lang = false, has_rev = false;
    LibKind kind = LibKind::Ordinary;
    SystemLang_t lang = LANG_ZH;
    uint32_t expected_rev = 0;
    PrescriptId id;
    if (!LibParseKind(ctx, req["kind"], true, has_kind, kind) ||
        !LibParseLang(ctx, req["lang"], true, true, has_lang, lang) ||
        !LibParseUuid(ctx, req["id"], id) ||
        !LibParseExpectedRevision(ctx, req["expected_revision"], false, has_rev, expected_rev))
        return;
    if (kind == LibKind::Special)
    {
        ctx.error("UNSUPPORTED_KIND", "special");
        return;
    }

    LibMetaSnapshot meta;
    if (!LibEnsureReady(ctx, kind, lang, meta))
        return;

    SysOpResult res = SysOpResult::Error("UNSUPPORTED_KIND");
    switch (kind)
    {
    case LibKind::Ordinary:
        res = SysOrdinaryPrescripts::DeleteContent(lang, id, has_rev, expected_rev);
        break;
    case LibKind::Special:
        res = SysOpResult::Error("UNSUPPORTED_KIND", "special");
        break;
    case LibKind::Oracle:
        res = sysOracle.deleteContent(lang, id, has_rev, expected_rev);
        break;
    }
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    const LibMetaSnapshot after = LibReadMeta(kind, lang);
    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["kind"] = LibKindName(kind);
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = after.library_id.string();
    reply["revision"] = after.revision;
    reply["id"] = id.string();
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitLibChanged(LibKindName(kind), lang, after.library_id, after.revision, "delete", &id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// LIB.EXPORT：导出完整 schema 2 独立库 JSON（不含设备链条进度），经框架分块发送。
static void Cmd_LibExport(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!LibParsePayload(ctx, args, req))
        return;

    bool has_kind = false, has_lang = false;
    LibKind kind = LibKind::Ordinary;
    SystemLang_t lang = LANG_ZH;
    if (!LibParseKind(ctx, req["kind"], true, has_kind, kind) ||
        !LibParseLang(ctx, req["lang"], true, true, has_lang, lang))
        return;

    LibMetaSnapshot meta;
    if (!LibEnsureReady(ctx, kind, lang, meta))
        return;

    JsonDocument exported(SysPsramJsonAllocator::Instance());
    SysOpResult res = SysOpResult::Error("UNSUPPORTED_KIND");
    switch (kind)
    {
    case LibKind::Ordinary:
        res = SysOrdinaryPrescripts::ExportLibrary(lang, exported);
        break;
    case LibKind::Special:
        res = sysSpecials.exportLibrary(lang, exported);
        break;
    case LibKind::Oracle:
        res = sysOracle.exportLibrary(lang, exported);
        break;
    }
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    const size_t bytes_len = measureJson(exported);
    if (bytes_len > PrescriptConst::XFER_MAX_EXPORT_BYTES)
    {
        ctx.error("TOO_LARGE");
        return;
    }
    uint8_t *buffer = nullptr;
    if (bytes_len > 0)
    {
        buffer = static_cast<uint8_t *>(SysPsramJsonAllocator::Instance()->allocate(bytes_len + 1));
        if (!buffer)
        {
            ctx.error("OUT_OF_MEMORY");
            return;
        }
        const size_t written = serializeJson(exported, reinterpret_cast<char *>(buffer), bytes_len + 1);
        if (written != bytes_len)
        {
            SysPsramJsonAllocator::Instance()->deallocate(buffer);
            ctx.error("OUT_OF_MEMORY");
            return;
        }
    }

    JsonDocument chunk_meta(SysPsramJsonAllocator::Instance());
    chunk_meta["kind"] = LibKindName(kind);
    chunk_meta["lang"] = TerminalLang::Code(lang);
    chunk_meta["library_id"] = meta.library_id.string();
    chunk_meta["revision"] = meta.revision;
    chunk_meta["schema_version"] = (kind == LibKind::Special) ? 3 : 2;
    (void)ctx.sendChunkedBytes(buffer, bytes_len, chunk_meta);
    if (buffer)
        SysPsramJsonAllocator::Instance()->deallocate(buffer);
}

// LIB.IMPORT：经 XFER 分块上传或直发接收完整 schema 2 文档并执行乐观锁整库替换。
static void Cmd_LibImport(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!LibParsePayload(ctx, args, req))
        return;

    bool has_kind = false, has_lang = false, has_rev = false;
    LibKind kind = LibKind::Ordinary;
    SystemLang_t lang = LANG_ZH;
    uint32_t expected_rev = 0;
    if (!LibParseKind(ctx, req["kind"], true, has_kind, kind) ||
        !LibParseLang(ctx, req["lang"], true, true, has_lang, lang) ||
        !LibParseExpectedRevision(ctx, req["expected_revision"], true, has_rev, expected_rev))
        return;

    const JsonVariantConst doc_val = req["document"];
    if (doc_val.isUnbound() || doc_val.isNull())
    {
        ctx.error("ARG_MISSING", "document");
        return;
    }
    if (!doc_val.is<JsonObjectConst>())
    {
        ctx.error("ARG_FORMAT", "document");
        return;
    }

    LibMetaSnapshot meta;
    if (!LibEnsureReady(ctx, kind, lang, meta))
        return;

    JsonDocument document(SysPsramJsonAllocator::Instance());
    if (!document.set(doc_val) || document.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }

    SysOpResult res = SysOpResult::Error("UNSUPPORTED_KIND");
    switch (kind)
    {
    case LibKind::Ordinary:
        res = SysOrdinaryPrescripts::ReplaceLibrary(lang, document, expected_rev);
        break;
    case LibKind::Special:
        res = sysSpecials.replaceLibrary(lang, document, expected_rev);
        break;
    case LibKind::Oracle:
        res = sysOracle.replaceLibrary(lang, document, expected_rev);
        break;
    }
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    const LibMetaSnapshot after = LibReadMeta(kind, lang);
    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["kind"] = LibKindName(kind);
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = after.library_id.string();
    reply["revision"] = after.revision;
    reply["count"] = static_cast<uint32_t>(after.count);
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitLibChanged(LibKindName(kind), lang, after.library_id, after.revision, "import", nullptr);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

static const SysCmdSpec kLibCmds[] = {
    {"INFO", nullptr, 0, CMD_JSON_PAYLOAD | CMD_JSON_OPTIONAL, Cmd_LibInfo, nullptr},
    {"LIST", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_LibList, nullptr},
    {"GET", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_LibGet, nullptr},
    {"ADD", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_LibAdd, nullptr},
    {"UPDATE", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_LibUpdate, nullptr},
    {"DELETE", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_LibDelete, nullptr},
    {"EXPORT", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_LibExport, nullptr},
    {"IMPORT", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_LibImport, nullptr},
};

static const SysCmdGroup kLibGroup = {"LIB", 1, SRC_BLE | SRC_SERIAL, kLibCmds, SYS_COUNT_OF(kLibCmds)};

static void Prescript_RegisterCommands()
{
    SysCommand_RegisterGroup(&kLibGroup);
}

// ===== 【蓝牙命令区结束】 =====
