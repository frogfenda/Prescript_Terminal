// 文件：src/apps/app_push_notify.cpp
/*
【模块职责】指令到达弹窗。

触发来源包括自动推送、日程/闹钟、BLE/NFC 自定义通知和特殊指令强制触发。
本 App 不解码指令正文，只负责用全屏警报动画提示“有指令到达”，
用户短按后进入 app_prescript 继续执行乱码/解码动画。

大屏适配说明：
- 旧版本只在屏幕中央闪烁一行标题；
- 当前版本增加响应式边框、底部提示和居中标题区域；
- 闪烁节奏和音效/震动节奏保持不变，避免改变原有“指令突入”体验。
*/
#include "sys/app_base.h"
#include "sys/app_manager.h"
#include <stdio.h>
#include <string.h>
#include "sys/sys_haptic.h"
#include "sys/sys_feedback.h"
#include "sys/resources/sys_specials.h"
#include "sys/sys_command_result.h"
#include "sys/sys_command_registry.h"
#include "sys/sys_protocol.h"
#include "sys/sys_reminder.h"
#include "sys/sys_psram_json.h"
#include "lang/terminal_lang.h"
#include "hal/hal.h"
#include "sys/sys_audio.h"
#include "ui/ui_theme.h"
#include "ui/ui_text.h"

bool g_push_notify_keep_stack = false;
// 注册 PUSH 和 SPC 命令组；定义在文件末尾的【蓝牙命令区】。
static void PushNotify_RegisterCommands();


// 普通随机、自定义、特殊强制均先准备完整快照，导航只保留这一个入口。
void PushNotify_Trigger_Prepared(bool keep_stack)
{
    g_push_notify_keep_stack = keep_stack;
    appManager.resetIdleTimer();

    if (keep_stack)
    {
        if (appManager.isCurrent(AppId::PushNotify) || appManager.isCurrent(AppId::Prescript))
        {
            appManager.replace(AppId::PushNotify);
        }
        else if (appManager.isCurrent(AppId::Standby))
        {
            g_push_notify_keep_stack = false;
            appManager.launch(AppId::PushNotify);
        }
        else
        {
            appManager.push(AppId::PushNotify);
        }
    }
    else
    {
        appManager.launch(AppId::PushNotify);
    }
}

class AppPushNotify : public AppBase
{
private:
    uint32_t blink_timer;
    bool show_text;

    void drawAlarmFrame(uint16_t color)
    {
        int sw = HAL_Get_Screen_Width();
        int sh = HAL_Get_Screen_Height();
        int margin = max(12, sw / 34);
        int corner = UITheme::Frame::CornerSize() + 3;

        // 四角短线形成警报框，避免整屏大矩形过重，同时适合 428×142 长条比例。
        HAL_Draw_Line(margin, margin, margin + corner, margin, color);
        HAL_Draw_Line(margin, margin, margin, margin + corner, color);
        HAL_Draw_Line(sw - margin, margin, sw - margin - corner, margin, color);
        HAL_Draw_Line(sw - margin, margin, sw - margin, margin + corner, color);
        HAL_Draw_Line(margin, sh - margin, margin + corner, sh - margin, color);
        HAL_Draw_Line(margin, sh - margin, margin, sh - margin - corner, color);
        HAL_Draw_Line(sw - margin, sh - margin, sw - margin - corner, sh - margin, color);
        HAL_Draw_Line(sw - margin, sh - margin, sw - margin, sh - margin - corner, color);
    }

    void drawUI()
    {
        HAL_Sprite_Clear();

        const auto &res = SysReminder_Presented();
        uint16_t color = show_text ? res.color : TFT_DARKGREY;
        drawAlarmFrame(color);

        int sw = HAL_Get_Screen_Width();
        int sh = HAL_Get_Screen_Height();

        // 闪烁时只隐藏标题正文，外框保留，形成“信号正在压入”的警报感。
        if (show_text)
        {
            // 标题在边框内按真实标题字体省略；保留完整业务标题，不影响后续正文或队列内容。
            const int margin = max(12, sw / 34) + UITheme::Frame::CornerSize() + 3;
            const String title = UIText::FitLineWithEllipsis(res.title.c_str(), sw - 2 * margin, HAL_FONT_TITLE);
            int title_w = HAL_Get_Text_Width_Font(title.c_str(), HAL_FONT_TITLE);
            int title_y = (sh - HAL_Get_Font_Line_Height(HAL_FONT_TITLE)) / 2 - 3;
            HAL_Screen_ShowLine_Font((sw - title_w) / 2, title_y, title.c_str(), HAL_FONT_TITLE, res.color);
        }

        

        HAL_Screen_Update();
    }

public:
    void onSystemInit() override
    {
        PushNotify_RegisterCommands();
    }

    void onCreate() override
    {
        blink_timer = millis();
        show_text = true;

        /*
         * 先绘制警报画面，再播放进入音效。
         *
         * 这不是改变“指令无法拒绝”的交互设定：长按仍然复用短按接收指令。
         * 这里只调整进入弹窗的显示顺序，避免三段警报音阻塞期间屏幕仍停留在上一页，
         * 让用户先看到“指令已压入”的全屏警报，再听到警报音。
         */
        drawUI();

        // 弹窗进入音统一走 Feedback 中心，避免 PushNotify 直接散落音频/震动实现。
        Feedback_PlayAlertSequence();
    }

    void onLoop() override
    {
        if (millis() - blink_timer > 600)
        {
            blink_timer = millis();
            show_text = !show_text;

            if (show_text)
            {
                // 闪烁脉冲也统一走 Feedback 中心，音频和震动保持同一套警报语义。
                Feedback_PlayAlertPulse();
            }

            drawUI();
        }
    }

    void onDestroy() override {}
    void onKnob(int delta) override {}

    void onKeyShort() override
    {
        SYS_SOUND_CONFIRM();

        // 告诉指令解码器使用已经抽好的结果，不再重新抽取。
        extern void Prescript_Prepare_PreRolled();
        Prescript_Prepare_PreRolled();

        if (g_push_notify_keep_stack)
            appManager.replace(AppId::Prescript);
        else
            appManager.launch(AppId::Prescript);
    }

    void onKeyLong() override { onKeyShort(); }
};

AppPushNotify instancePushNotify;
AppBase *appPushNotify = &instancePushNotify;

// ===== 【蓝牙命令区】PUSH 推送 =====
// 统一推送入口（PUSH 组 v3）与特殊指令链条管理（SPC 组 v2）。
// 两者共同放在本蓝牙命令区，便于协议宿主测试自动抽取验证，BLE / NFC / 串口共用。

static bool PushSpcParsePayload(SysCmdCtx &ctx, const SysCmdArgs &args, JsonDocument &doc)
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

static bool SpcParseLang(SysCmdCtx &ctx, JsonVariantConst val, SystemLang_t &out)
{
    if (val.isUnbound() || val.isNull())
    {
        out = appManager.getLanguage();
        return true;
    }
    if (!val.is<const char *>())
    {
        ctx.error("ARG_FORMAT", "lang");
        return false;
    }
    const char *s = val.as<const char *>();
    if (strcmp(s, "ZH") == 0)
        out = LANG_ZH;
    else if (strcmp(s, "EN") == 0)
        out = LANG_EN;
    else
    {
        ctx.error("ARG_RANGE", "lang");
        return false;
    }
    if (!TerminalLang::Accepts(out))
    {
        ctx.error("LANG_LOCKED", TerminalLang::Code(TerminalLang::DEFAULT_LANG));
        return false;
    }
    return true;
}

static bool SpcEnsureReady(SysCmdCtx &ctx, SystemLang_t lang)
{
    if (!sysSpecials.isLoaded(lang))
    {
        ctx.error("LANG_NOT_LOADED");
        return false;
    }
    if (!sysSpecials.ready(lang))
    {
        ctx.error("STORAGE_UNAVAILABLE");
        return false;
    }
    return true;
}

static bool SpcParseUuidField(SysCmdCtx &ctx, JsonVariantConst val, const char *field, bool required,
                              bool &has_out, PrescriptId &out)
{
    has_out = false;
    out = PrescriptId{};
    if (val.isUnbound() || val.isNull())
    {
        if (required)
        {
            ctx.error("ARG_MISSING", field);
            return false;
        }
        return true;
    }
    if (!val.is<const char *>() || !out.parse(val.as<const char *>()))
    {
        ctx.error("ARG_FORMAT", field);
        return false;
    }
    has_out = true;
    return true;
}

static bool SpcParseBpField(SysCmdCtx &ctx, JsonVariantConst val, const char *field, bool &has_out, uint16_t &out)
{
    has_out = false;
    out = 0;
    if (val.isUnbound() || val.isNull())
        return true;
    if (!val.is<int64_t>())
    {
        ctx.error("ARG_FORMAT", field);
        return false;
    }
    const int64_t raw = val.as<int64_t>();
    if (raw < 0 || raw > 10000)
    {
        ctx.error("ARG_RANGE", field);
        return false;
    }
    has_out = true;
    out = static_cast<uint16_t>(raw);
    return true;
}

static void SpcEncodeChainHeader(const SpecialChain &chain, JsonObject out)
{
    const bool active = sysSpecials.isActiveChain(chain.id);
    out["id"] = chain.id.string();
    out["code"] = chain.code.c_str();
    out["name"] = chain.name.c_str();
    out["first_bp"] = chain.first_bp;
    out["increment_bp"] = chain.increment_bp;
    out["enabled"] = chain.enabled;
    out["step_count"] = static_cast<uint32_t>(chain.steps.size());
    out["active"] = active;
    out["next_index"] = active ? sysSpecials.activeNextStepIndex(chain) : -1;
    out["miss_count"] = active ? sysSpecials.activeState().miss_count : 0;
}

static void EmitSpcChanged(SystemLang_t lang, const char *op, const PrescriptId *chain_id)
{
    JsonDocument event(SysPsramJsonAllocator::Instance());
    event["lang"] = TerminalLang::Code(lang);
    event["library_id"] = sysSpecials.libraryId().string();
    event["revision"] = sysSpecials.revision();
    event["op"] = op;
    event["chain_id"] = (chain_id && !chain_id->empty()) ? chain_id->string() : String("");
    if (!event.overflowed())
        SysCommand_Event("SPC.CHANGED", event);
}

// PUSH.SEND：按 JSON 载荷执行统一推送（支持直发或通过 XFER 分块上传长文本；special 支持任意步骤起播）。
static void Cmd_PushSend(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument doc(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, doc))
        return;

    const JsonVariantConst source_val = doc["source"];
    if (source_val.isUnbound() || source_val.isNull())
    {
        ctx.error("ARG_MISSING", "source");
        return;
    }
    if (!source_val.is<const char *>())
    {
        ctx.error("ARG_FORMAT", "source");
        return;
    }
    const char *source = source_val.as<const char *>();
    const bool is_content = (strcmp(source, "content") == 0);
    const bool is_random = (strcmp(source, "random") == 0);
    const bool is_special = (strcmp(source, "special") == 0);
    if (!is_content && !is_random && !is_special)
    {
        ctx.error("ARG_RANGE", "source");
        return;
    }

    DeliveryOptions options;
    options.delivery = is_special ? SysReminderDelivery::Immediate : SysReminderDelivery::Queue;
    options.presentation = is_special ? SysReminderPresentation::Interrupt : SysReminderPresentation::ReturnToPrevious;

    const JsonVariantConst delivery_val = doc["delivery"];
    if (!delivery_val.isUnbound() && !delivery_val.isNull())
    {
        if (!delivery_val.is<const char *>())
        {
            ctx.error("ARG_FORMAT", "delivery");
            return;
        }
        const char *d = delivery_val.as<const char *>();
        if (strcmp(d, "queue") == 0)
            options.delivery = SysReminderDelivery::Queue;
        else if (strcmp(d, "immediate") == 0)
            options.delivery = SysReminderDelivery::Immediate;
        else
        {
            ctx.error("ARG_RANGE", "delivery");
            return;
        }
    }

    const JsonVariantConst pres_val = doc["presentation"];
    if (!pres_val.isUnbound() && !pres_val.isNull())
    {
        if (!pres_val.is<const char *>())
        {
            ctx.error("ARG_FORMAT", "presentation");
            return;
        }
        const char *p = pres_val.as<const char *>();
        if (strcmp(p, "return") == 0)
            options.presentation = SysReminderPresentation::ReturnToPrevious;
        else if (strcmp(p, "interrupt") == 0)
            options.presentation = SysReminderPresentation::Interrupt;
        else
        {
            ctx.error("ARG_RANGE", "presentation");
            return;
        }
    }

    PrescriptId actual_id;
    SysOpResult res = SysOpResult::Error("INVALID_SOURCE");
    if (is_content)
    {
        const JsonVariantConst content_val = doc["content"];
        if (content_val.isUnbound() || content_val.isNull())
        {
            ctx.error("ARG_MISSING", "content");
            return;
        }
        if (!content_val.is<JsonObjectConst>())
        {
            ctx.error("ARG_FORMAT", "content");
            return;
        }
        PrescriptContent parsed;
        res = SysPrescript::DecodeNewContent(content_val.as<JsonObjectConst>(), true, parsed);
        if (!res.ok())
        {
            ctx.ack(res);
            return;
        }
        res = SysReminder_Submit(PrescriptRequest::Direct(PrescriptContentView(parsed)), options, &actual_id);
    }
    else if (is_random)
    {
        res = SysReminder_Submit(PrescriptRequest::Random(), options, &actual_id);
    }
    else
    {
        const JsonVariantConst target_val = doc["target_id"];
        if (target_val.isUnbound() || target_val.isNull())
        {
            ctx.error("ARG_MISSING", "target_id");
            return;
        }
        if (!target_val.is<const char *>())
        {
            ctx.error("ARG_FORMAT", "target_id");
            return;
        }
        const char *target_id = target_val.as<const char *>();
        if (target_id[0] == '\0')
        {
            ctx.error("ARG_MISSING", "target_id");
            return;
        }
        bool restart = true;
        const JsonVariantConst mode_val = doc["mode"];
        if (!mode_val.isUnbound() && !mode_val.isNull())
        {
            if (!mode_val.is<const char *>())
            {
                ctx.error("ARG_FORMAT", "mode");
                return;
            }
            const char *mode = mode_val.as<const char *>();
            if (strcmp(mode, "restart") == 0)
                restart = true;
            else if (strcmp(mode, "continue") == 0)
                restart = false;
            else
            {
                ctx.error("ARG_RANGE", "mode");
                return;
            }
        }

        bool has_step_id = false;
        PrescriptId step_id;
        if (!SpcParseUuidField(ctx, doc["step_id"], "step_id", false, has_step_id, step_id))
            return;

        int32_t step_index = -1;
        const JsonVariantConst step_idx_val = doc["step_index"];
        if (!step_idx_val.isUnbound() && !step_idx_val.isNull())
        {
            if (has_step_id)
            {
                ctx.error("ARG_FORMAT", "step");
                return;
            }
            if (!step_idx_val.is<int64_t>())
            {
                ctx.error("ARG_FORMAT", "step_index");
                return;
            }
            const int64_t raw = step_idx_val.as<int64_t>();
            if (raw < 0 || raw >= PrescriptConst::MAX_CHAIN_STEPS)
            {
                ctx.error("ARG_RANGE", "step_index");
                return;
            }
            step_index = static_cast<int32_t>(raw);
        }

        res = SysReminder_Submit(PrescriptRequest::SpecialTarget(target_id, step_id, step_index, !restart),
                                 options, &actual_id);
    }

    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["status"] = (options.delivery == SysReminderDelivery::Queue) ? "queued" : "presented";
    reply["source"] = source;
    reply["id"] = actual_id.empty() ? String("") : actual_id.string();
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    ctx.data(reply);
    ctx.ack(res);
}

// SPC.LIST：懒加载全部特殊链条摘要（标题/代号/概率/步数/活跃态与第 1 条步骤预览），末行附 meta 汇总。
static void Cmd_SpcList(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    SystemLang_t lang = appManager.getLanguage();
    if (args.hasJsonPayload())
    {
        JsonDocument req(SysPsramJsonAllocator::Instance());
        if (!PushSpcParsePayload(ctx, args, req))
            return;
        if (!SpcParseLang(ctx, req["lang"], lang))
            return;
    }
    if (!SpcEnsureReady(ctx, lang))
        return;

    const size_t total = sysSpecials.chainCount();
    for (size_t i = 0; i < total; ++i)
    {
        const SpecialChain *chain = sysSpecials.chainAt(i);
        if (!chain)
            break;
        JsonDocument row(SysPsramJsonAllocator::Instance());
        JsonObject obj = row.to<JsonObject>();
        SpcEncodeChainHeader(*chain, obj);
        if (!chain->steps.empty())
            SysPrescript::Encode(chain->steps[0], obj["first_item"].to<JsonObject>());
        if (row.overflowed())
        {
            ctx.error("OUT_OF_MEMORY");
            return;
        }
        if (!ctx.data(row))
            return;
    }

    const SpecialActiveState &state = sysSpecials.activeState();
    JsonDocument meta(SysPsramJsonAllocator::Instance());
    meta["meta"] = true;
    meta["lang"] = TerminalLang::Code(lang);
    meta["library_id"] = sysSpecials.libraryId().string();
    meta["revision"] = sysSpecials.revision();
    meta["count"] = static_cast<uint32_t>(total);
    meta["active_chain_id"] = state.active_chain.empty() ? String("") : state.active_chain.string();
    meta["next_step_id"] = state.next_step.empty() ? String("") : state.next_step.string();
    meta["miss_count"] = state.miss_count;
    if (meta.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    if (!ctx.data(meta))
        return;
    ctx.ok("END", String(static_cast<unsigned long>(total)));
}

// SPC.GET：懒加载单条特殊链条的元信息与全部有序步骤（支持按 UUID 或 code 查询）。
static void Cmd_SpcGet(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, req))
        return;

    SystemLang_t lang = appManager.getLanguage();
    if (!SpcParseLang(ctx, req["lang"], lang))
        return;

    const JsonVariantConst cid_val = req["chain_id"];
    if (cid_val.isUnbound() || cid_val.isNull())
    {
        ctx.error("ARG_MISSING", "chain_id");
        return;
    }
    if (!cid_val.is<const char *>())
    {
        ctx.error("ARG_FORMAT", "chain_id");
        return;
    }
    String query(cid_val.as<const char *>());
    query.trim();
    if (query.isEmpty())
    {
        ctx.error("ARG_MISSING", "chain_id");
        return;
    }
    if (!SpcEnsureReady(ctx, lang))
        return;

    const SpecialChain *chain = sysSpecials.findChainByQuery(query);
    if (!chain)
    {
        ctx.error("NOT_FOUND");
        return;
    }

    JsonDocument header(SysPsramJsonAllocator::Instance());
    JsonObject hobj = header.to<JsonObject>();
    hobj["meta"] = true;
    hobj["lang"] = TerminalLang::Code(lang);
    hobj["library_id"] = sysSpecials.libraryId().string();
    hobj["revision"] = sysSpecials.revision();
    SpcEncodeChainHeader(*chain, hobj);
    if (header.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    if (!ctx.data(header))
        return;

    for (size_t i = 0; i < chain->steps.size(); ++i)
    {
        JsonDocument row(SysPsramJsonAllocator::Instance());
        JsonObject robj = row.to<JsonObject>();
        robj["index"] = static_cast<uint32_t>(i);
        SysPrescript::Encode(chain->steps[i], robj);
        if (row.overflowed())
        {
            ctx.error("OUT_OF_MEMORY");
            return;
        }
        if (!ctx.data(row))
            return;
    }
    ctx.ok("END", String(static_cast<unsigned long>(chain->steps.size())));
}

// SPC.CHAIN_SAVE：创建新链条（允许空链条，须提供标题与两个概率）或更新已有链条元信息。
static void Cmd_SpcChainSave(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, req))
        return;

    SystemLang_t lang = appManager.getLanguage();
    if (!SpcParseLang(ctx, req["lang"], lang))
        return;
    if (!SpcEnsureReady(ctx, lang))
        return;

    SpecialChainMeta meta;
    bool has_id = false;
    if (!SpcParseUuidField(ctx, req["id"], "id", false, has_id, meta.id))
        return;

    bool has_name = false;
    const JsonVariantConst name_val = req["name"];
    if (!name_val.isUnbound() && !name_val.isNull())
    {
        if (!name_val.is<const char *>())
        {
            ctx.error("ARG_FORMAT", "name");
            return;
        }
        meta.name = name_val.as<const char *>();
        meta.name.trim();
        has_name = true;
    }

    bool has_code = false;
    bool clear_code = false;
    const JsonVariantConst code_val = req["code"];
    if (!code_val.isUnbound())
    {
        if (code_val.isNull())
        {
            has_code = true;
            clear_code = true;
        }
        else if (code_val.is<const char *>())
        {
            meta.code = code_val.as<const char *>();
            meta.code.trim();
            has_code = true;
            clear_code = meta.code.length() == 0;
        }
        else
        {
            ctx.error("ARG_FORMAT", "code");
            return;
        }
    }

    bool has_first_bp = false;
    bool has_increment_bp = false;
    if (!SpcParseBpField(ctx, req["first_bp"], "first_bp", has_first_bp, meta.first_bp) ||
        !SpcParseBpField(ctx, req["increment_bp"], "increment_bp", has_increment_bp, meta.increment_bp))
        return;

    bool has_enabled = false;
    const JsonVariantConst enabled_val = req["enabled"];
    if (!enabled_val.isUnbound() && !enabled_val.isNull())
    {
        if (!enabled_val.is<bool>())
        {
            ctx.error("ARG_FORMAT", "enabled");
            return;
        }
        meta.enabled = enabled_val.as<bool>();
        has_enabled = true;
    }

    if (!has_id)
    {
        if (!has_name)
        {
            ctx.error("ARG_MISSING", "name");
            return;
        }
        if (!has_first_bp)
        {
            ctx.error("ARG_MISSING", "first_bp");
            return;
        }
        if (!has_increment_bp)
        {
            ctx.error("ARG_MISSING", "increment_bp");
            return;
        }
    }

    PrescriptId saved_id;
    const auto res = sysSpecials.saveChain(lang, meta, has_name, has_code, clear_code,
                                           has_first_bp, has_increment_bp, has_enabled, &saved_id);
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    const SpecialChain *chain = sysSpecials.findChain(saved_id);
    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = sysSpecials.libraryId().string();
    reply["revision"] = sysSpecials.revision();
    if (chain)
        SpcEncodeChainHeader(*chain, reply["chain"].to<JsonObject>());
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitSpcChanged(lang, "chain_save", &saved_id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// SPC.CHAIN_DEL：按 UUID 删除整条特殊链条（活跃链条拒绝并返回 STATE_CONFLICT）。
static void Cmd_SpcChainDel(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, req))
        return;

    SystemLang_t lang = appManager.getLanguage();
    PrescriptId chain_id;
    bool has_id = false;
    if (!SpcParseLang(ctx, req["lang"], lang) ||
        !SpcParseUuidField(ctx, req["chain_id"], "chain_id", true, has_id, chain_id) ||
        !SpcEnsureReady(ctx, lang))
        return;

    const auto res = sysSpecials.deleteChain(lang, chain_id);
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = sysSpecials.libraryId().string();
    reply["revision"] = sysSpecials.revision();
    reply["chain_id"] = chain_id.string();
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitSpcChanged(lang, "chain_del", &chain_id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// SPC.STEP_ADD：向链条末尾或指定下标插入一条步骤（支持 XFER 分块上传长文本）。
static void Cmd_SpcStepAdd(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, req))
        return;

    SystemLang_t lang = appManager.getLanguage();
    PrescriptId chain_id;
    bool has_cid = false;
    if (!SpcParseLang(ctx, req["lang"], lang) ||
        !SpcParseUuidField(ctx, req["chain_id"], "chain_id", true, has_cid, chain_id))
        return;

    bool has_index = false;
    size_t insert_index = 0;
    const JsonVariantConst idx_val = req["index"];
    if (!idx_val.isUnbound() && !idx_val.isNull())
    {
        if (!idx_val.is<int64_t>())
        {
            ctx.error("ARG_FORMAT", "index");
            return;
        }
        const int64_t raw = idx_val.as<int64_t>();
        if (raw < 0 || raw > PrescriptConst::MAX_CHAIN_STEPS)
        {
            ctx.error("ARG_RANGE", "index");
            return;
        }
        has_index = true;
        insert_index = static_cast<size_t>(raw);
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
    if (!SpcEnsureReady(ctx, lang))
        return;

    PrescriptContent parsed;
    const auto dec = SysPrescript::DecodeNewContent(item_val.as<JsonObjectConst>(), true, parsed);
    if (!dec.ok())
    {
        ctx.ack(dec);
        return;
    }

    PrescriptContent saved;
    size_t saved_index = 0;
    const auto res = sysSpecials.addStep(lang, chain_id, parsed, has_index, insert_index, &saved, &saved_index);
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = sysSpecials.libraryId().string();
    reply["revision"] = sysSpecials.revision();
    reply["chain_id"] = chain_id.string();
    reply["index"] = static_cast<uint32_t>(saved_index);
    SysPrescript::Encode(saved, reply["item"].to<JsonObject>());
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitSpcChanged(lang, "step_add", &chain_id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// SPC.STEP_UPDATE：按 PATCH 语义更新链条内指定步骤的内容属性（支持 XFER 长文本）。
static void Cmd_SpcStepUpdate(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, req))
        return;

    SystemLang_t lang = appManager.getLanguage();
    PrescriptId chain_id, step_id;
    bool has_cid = false, has_sid = false;
    if (!SpcParseLang(ctx, req["lang"], lang) ||
        !SpcParseUuidField(ctx, req["chain_id"], "chain_id", true, has_cid, chain_id) ||
        !SpcParseUuidField(ctx, req["step_id"], "step_id", true, has_sid, step_id))
        return;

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
    if (!SpcEnsureReady(ctx, lang))
        return;

    const SpecialChain *chain = sysSpecials.findChain(chain_id);
    if (!chain)
    {
        ctx.error("NOT_FOUND");
        return;
    }
    if (sysSpecials.isActiveChain(chain->id))
    {
        ctx.error("STATE_CONFLICT");
        return;
    }

    const PrescriptContent *existing = nullptr;
    size_t step_index = 0;
    for (size_t i = 0; i < chain->steps.size(); ++i)
    {
        if (chain->steps[i].id == step_id)
        {
            existing = &chain->steps[i];
            step_index = i;
            break;
        }
    }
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

    const auto res = sysSpecials.updateStep(lang, chain_id, step_id, updated);
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    const SpecialChain *after_chain = sysSpecials.findChain(chain_id);
    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = sysSpecials.libraryId().string();
    reply["revision"] = sysSpecials.revision();
    reply["chain_id"] = chain_id.string();
    reply["index"] = static_cast<uint32_t>(step_index);
    if (after_chain && step_index < after_chain->steps.size())
        SysPrescript::Encode(after_chain->steps[step_index], reply["item"].to<JsonObject>());
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitSpcChanged(lang, "step_update", &chain_id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// SPC.STEP_DEL：删除链条内指定步骤（允许删除至 0 步骤空链条）。
static void Cmd_SpcStepDel(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, req))
        return;

    SystemLang_t lang = appManager.getLanguage();
    PrescriptId chain_id, step_id;
    bool has_cid = false, has_sid = false;
    if (!SpcParseLang(ctx, req["lang"], lang) ||
        !SpcParseUuidField(ctx, req["chain_id"], "chain_id", true, has_cid, chain_id) ||
        !SpcParseUuidField(ctx, req["step_id"], "step_id", true, has_sid, step_id) ||
        !SpcEnsureReady(ctx, lang))
        return;

    const auto res = sysSpecials.deleteStep(lang, chain_id, step_id);
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = sysSpecials.libraryId().string();
    reply["revision"] = sysSpecials.revision();
    reply["chain_id"] = chain_id.string();
    reply["step_id"] = step_id.string();
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitSpcChanged(lang, "step_del", &chain_id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// SPC.STEP_REORDER：按给定完整步骤 UUID 排列原子重排链条内步骤顺序（支持 XFER 长列表）。
static void Cmd_SpcStepReorder(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    JsonDocument req(SysPsramJsonAllocator::Instance());
    if (!PushSpcParsePayload(ctx, args, req))
        return;

    SystemLang_t lang = appManager.getLanguage();
    PrescriptId chain_id;
    bool has_cid = false;
    if (!SpcParseLang(ctx, req["lang"], lang) ||
        !SpcParseUuidField(ctx, req["chain_id"], "chain_id", true, has_cid, chain_id))
        return;

    const JsonVariantConst ids_val = req["step_ids"];
    if (ids_val.isUnbound() || ids_val.isNull())
    {
        ctx.error("ARG_MISSING", "step_ids");
        return;
    }
    if (!ids_val.is<JsonArrayConst>())
    {
        ctx.error("ARG_FORMAT", "step_ids");
        return;
    }
    if (!SpcEnsureReady(ctx, lang))
        return;

    const JsonArrayConst ids_arr = ids_val.as<JsonArrayConst>();
    if (ids_arr.size() > PrescriptConst::MAX_CHAIN_STEPS)
    {
        ctx.error("ARG_RANGE", "step_ids");
        return;
    }
    SysPsramVector<PrescriptId> ordered;
    ordered.reserve(ids_arr.size());
    for (JsonVariantConst entry : ids_arr)
    {
        PrescriptId sid;
        if (!entry.is<const char *>() || !sid.parse(entry.as<const char *>()))
        {
            ctx.error("ARG_FORMAT", "step_ids");
            return;
        }
        ordered.push_back(sid);
    }

    const auto res = sysSpecials.reorderSteps(lang, chain_id, ordered);
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["lang"] = TerminalLang::Code(lang);
    reply["library_id"] = sysSpecials.libraryId().string();
    reply["revision"] = sysSpecials.revision();
    reply["chain_id"] = chain_id.string();
    reply["step_count"] = static_cast<uint32_t>(ordered.size());
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitSpcChanged(lang, "step_reorder", &chain_id);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

// SPC.STATE_RESET：重置当前语言 NVS 中的活跃链条进度回空闲态，解除编辑互斥。
static void Cmd_SpcStateReset(SysCmdCtx &ctx, const SysCmdArgs &args)
{
    SystemLang_t lang = appManager.getLanguage();
    if (args.hasJsonPayload())
    {
        JsonDocument req(SysPsramJsonAllocator::Instance());
        if (!PushSpcParsePayload(ctx, args, req))
            return;
        if (!SpcParseLang(ctx, req["lang"], lang))
            return;
    }
    if (!SpcEnsureReady(ctx, lang))
        return;

    const auto res = sysSpecials.resetState(lang);
    if (!res.ok())
    {
        ctx.ack(res);
        return;
    }

    JsonDocument reply(SysPsramJsonAllocator::Instance());
    reply["lang"] = TerminalLang::Code(lang);
    reply["active_chain_id"] = "";
    reply["next_step_id"] = "";
    reply["miss_count"] = 0;
    if (reply.overflowed())
    {
        ctx.error("OUT_OF_MEMORY");
        return;
    }
    EmitSpcChanged(lang, "state_reset", nullptr);
    if (!ctx.data(reply))
        return;
    ctx.ack(res);
}

static const SysCmdSpec kPushCmds[] = {
    {"SEND", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_PushSend, nullptr},
};

static const SysCmdGroup kPushGroup = {"PUSH", 3, SRC_ALL, kPushCmds, SYS_COUNT_OF(kPushCmds)};

static const SysCmdSpec kSpcCmds[] = {
    {"LIST", nullptr, 0, CMD_JSON_PAYLOAD | CMD_JSON_OPTIONAL, Cmd_SpcList, nullptr},
    {"GET", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_SpcGet, nullptr},
    {"CHAIN_SAVE", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_SpcChainSave, nullptr},
    {"CHAIN_DEL", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_SpcChainDel, nullptr},
    {"STEP_ADD", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_SpcStepAdd, nullptr},
    {"STEP_UPDATE", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_SpcStepUpdate, nullptr},
    {"STEP_DEL", nullptr, 0, CMD_JSON_PAYLOAD, Cmd_SpcStepDel, nullptr},
    {"STEP_REORDER", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_SpcStepReorder, nullptr},
    {"STATE_RESET", nullptr, 0, CMD_JSON_PAYLOAD | CMD_JSON_OPTIONAL, Cmd_SpcStateReset, nullptr},
};

static const SysCmdGroup kSpcGroup = {"SPC", 2, SRC_BLE | SRC_SERIAL, kSpcCmds, SYS_COUNT_OF(kSpcCmds)};

static void PushNotify_RegisterCommands()
{
    SysCommand_RegisterGroup(&kPushGroup);
    SysCommand_RegisterGroup(&kSpcGroup);
}

// ===== 【蓝牙命令区结束】 =====
