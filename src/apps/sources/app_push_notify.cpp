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
// 统一推送入口（PUSH 组 v3）：支持 content / random / special 三类来源与投递选项，
// 替代已移除的旧 PUSH.TEXT / PUSH.SHOW / PUSH.NOW / SPC.* 命令，BLE / NFC / 串口共用。

// PUSH.SEND：按 JSON 载荷执行统一推送（支持直发或通过 XFER 分块上传长文本）。
static void Cmd_PushSend(SysCmdCtx &ctx, const SysCmdArgs &args)
{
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
        res = SysReminder_Submit(PrescriptRequest::SpecialStrict(target_id, restart), options, &actual_id);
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

static const SysCmdSpec kPushCmds[] = {
    {"SEND", nullptr, 0, CMD_JSON_PAYLOAD | CMD_ALLOW_XFER, Cmd_PushSend, nullptr},
};

static const SysCmdGroup kPushGroup = {"PUSH", 3, SRC_ALL, kPushCmds, SYS_COUNT_OF(kPushCmds)};

static void PushNotify_RegisterCommands()
{
    SysCommand_RegisterGroup(&kPushGroup);
}

// ===== 【蓝牙命令区结束】 =====
