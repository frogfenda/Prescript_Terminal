#include "ui/ui_boot.h"
#include "ui/boot/ui_boot_artwork.h"
#include "hal/hal.h"
#include "bsp/bsp_display_nv3007.h"
#include "sys/storage/sys_usb_mode.h"

#include <esp_timer.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace
{
    uint32_t s_active = 0, s_finish = 0, s_cancel = 0;
    uint32_t s_frames = 0, s_intervalCount = 0, s_maxRenderUs = 0, s_maxIntervalUs = 0;
    uint64_t s_intervalsUs = 0;
    uint64_t s_renderUs = 0;
    uint32_t s_maxRenderAtMs = 0;
    uint16_t s_intervalHistogram[64];
    bool s_emblemHeld = false, s_menuTransition = false;
    int64_t s_menuStartUs = 0, s_menuPreviousUs = 0;
    uint32_t s_menuFrames = 0, s_fadeFrames = 0, s_menuMaxIntervalUs = 0;
    constexpr int EmblemFadeMs = 250, MenuEntranceMs = UIMenuEntrance::DurationMs;
    UIBoot::MenuEntrance s_entrance;
    uint32_t s_entranceSeed = 0;
    float s_entranceMs = -1;
    UIMenuEntrance::RopeGrowth s_ropeGrowth[2];

    float EntranceProgress(float milliseconds, float start, float end)
    {
        const float t = fmaxf(0, fminf(1, (milliseconds-start)/(end-start)));
        return t*t*t*(t*(t*6-15)+10);
    }

    void Paint(void *)
    {
        UIBootArtwork::Frame frame;
        uint16_t row[UIBootArtwork::Width];
        const int64_t start = esp_timer_get_time();
        int64_t nextFrame = start, previousFrame = 0, closeStart = 0;
        while (!__atomic_load_n(&s_cancel, __ATOMIC_ACQUIRE))
        {
            const int64_t now = esp_timer_get_time();
            const int64_t elapsed = now - start;
            if (!closeStart && elapsed >= UIBootArtwork::IntroMs * 1000LL &&
                __atomic_load_n(&s_finish, __ATOMIC_ACQUIRE)) closeStart = now;
            const float close = closeStart ? fminf(1, (now-closeStart) / (UIBootArtwork::CloseMs*1000.0f)) : 0;
            UIBootArtwork::Prepare(frame, elapsed*.000001f, close);
            for (int y=0; y<UIBootArtwork::Height; ++y)
            {
                UIBootArtwork::RenderRowSwapped(frame,y,row);
                HAL_Sprite_CopyRawRow(y,reinterpret_cast<const uint8_t *>(row),sizeof(row));
            }
            const uint32_t renderUs = esp_timer_get_time()-now;
            s_renderUs+=renderUs;
            if (renderUs>s_maxRenderUs)
            {
                s_maxRenderUs=renderUs;
                s_maxRenderAtMs=elapsed/1000;
            }
            HAL_Screen_Update();
            const int64_t presented = esp_timer_get_time();
            if (previousFrame)
            {
                const uint32_t interval=presented-previousFrame;
                s_intervalsUs+=interval; ++s_intervalCount;
                if (interval>s_maxIntervalUs) s_maxIntervalUs=interval;
                ++s_intervalHistogram[min((uint32_t)63,interval/1000)];
            }
            previousFrame=presented;
            ++s_frames;
            if (close>=1) break;
            // The panel is the clock. A second 60 Hz deadline can drift across
            // the TE phase and waste a whole refresh even when drawing is fast.
            const auto display = BSP::DisplayNv3007::GetDiagnostics();
            if (display.teReady && display.teIrqAgeUs < display.tePeriodUs * 3)
            {
                vTaskDelay(1);
                nextFrame = presented;
                continue;
            }
            nextFrame+=16667;
            const int64_t remaining=nextFrame-esp_timer_get_time();
            if (remaining>1000) vTaskDelay(pdMS_TO_TICKS((uint32_t)(remaining/1000)));
            else
            {
                vTaskDelay(1);
                if (remaining < -16667) nextFrame=esp_timer_get_time();
            }
        }
        __atomic_store_n(&s_active,0U,__ATOMIC_RELEASE);
        vTaskDelete(nullptr);
    }

    void Join()
    {
        while (__atomic_load_n(&s_active,__ATOMIC_ACQUIRE))
        {
            SysUsbMode::Service();
            delay(1);
        }
    }
}

namespace UIBoot
{
    bool Begin()
    {
        if (__atomic_load_n(&s_active,__ATOMIC_ACQUIRE)) return true;
        s_emblemHeld = s_menuTransition = false;
        if (!BSP::DisplayNv3007::IsReady() || HAL_Get_Screen_Width()!=UIBootArtwork::Width ||
            HAL_Get_Screen_Height()!=UIBootArtwork::Height) return false;
        s_frames=s_intervalCount=s_maxRenderUs=s_maxIntervalUs=0;
        s_intervalsUs=0;
        s_renderUs=0;
        s_maxRenderAtMs=0;
        memset(s_intervalHistogram,0,sizeof(s_intervalHistogram));
        __atomic_store_n(&s_finish,0U,__ATOMIC_RELAXED);
        __atomic_store_n(&s_cancel,0U,__ATOMIC_RELAXED);
        __atomic_store_n(&s_active,1U,__ATOMIC_RELEASE);
        // Other startup work stays on core 1. This task alone draws the boot Sprite.
        if (xTaskCreatePinnedToCore(Paint,"boot-art",8192,nullptr,2,nullptr,0)!=pdPASS)
        {
            __atomic_store_n(&s_active,0U,__ATOMIC_RELEASE);
            return false;
        }
        return true;
    }

    void Finish()
    {
        if (!__atomic_load_n(&s_active,__ATOMIC_ACQUIRE)) return;
        __atomic_store_n(&s_finish,1U,__ATOMIC_RELEASE);
        Join();
        s_emblemHeld = !__atomic_load_n(&s_cancel,__ATOMIC_ACQUIRE) && s_frames > 0;
        uint32_t cumulative=0,p95=0;
        for (;p95<63;++p95)
        {
            cumulative+=s_intervalHistogram[p95];
            if (cumulative*100>=s_intervalCount*95) break;
        }
        Serial.printf("[开机动画] 帧=%lu，平均帧间隔=%.2fms，P95<%lums，最大=%.2fms，绘制平均=%.2fms，峰值=%.2fms@%lums。\n",
                      (unsigned long)s_frames,s_intervalCount ? s_intervalsUs*.001/s_intervalCount : 0,
                      (unsigned long)(p95+1),s_maxIntervalUs*.001,s_frames ? s_renderUs*.001/s_frames : 0,
                      s_maxRenderUs*.001,(unsigned long)s_maxRenderAtMs);
    }

    void Cancel()
    {
        s_emblemHeld = s_menuTransition = false;
        __atomic_store_n(&s_cancel,1U,__ATOMIC_RELEASE);
        Join();
    }

    void BeginMenuTransition()
    {
        if (!s_emblemHeld || __atomic_load_n(&s_active,__ATOMIC_ACQUIRE)) return;
        s_emblemHeld = false;
        s_menuTransition = true;
        s_menuStartUs = s_menuPreviousUs = 0;
        s_menuFrames = s_fadeFrames = s_menuMaxIntervalUs = 0;
        s_entrance = MenuEntrance(0);
        s_entranceSeed = esp_random();
        s_entranceMs = -1;
        for (unsigned strand=0; strand<2; ++strand)
            s_ropeGrowth[strand] = UIMenuEntrance::Rope(s_entranceSeed,strand,-1);
    }

    bool MenuTransitionActive() { return s_menuTransition; }
    void CancelMenuTransition() { s_menuTransition = false; s_entrance = MenuEntrance(); }
    MenuEntrance GetMenuEntrance() { return s_entrance; }
    UIMenuEntrance::Span GetLineGrowth(uint32_t key)
    {
        if (s_menuTransition) return UIMenuEntrance::Line(s_entranceSeed,key,s_entranceMs);
        const UIMenuEntrance::Span full = {0,1,true};
        return full;
    }
    UIMenuEntrance::RopeGrowth GetRopeGrowth(unsigned strand) { return s_ropeGrowth[strand]; }
    float GetMenuTextAlpha(uint32_t key)
    {
        return s_menuTransition ? UIMenuEntrance::Text(s_entranceSeed,key,s_entranceMs) : 1;
    }

    bool DrawMenuBackdrop()
    {
        if (!s_menuTransition) return false;
        const int64_t now = esp_timer_get_time();
        if (!s_menuStartUs) s_menuStartUs = now;
        if (s_menuPreviousUs && now-s_menuStartUs > EmblemFadeMs*1000)
            s_menuMaxIntervalUs = max(s_menuMaxIntervalUs, (uint32_t)(now-s_menuPreviousUs));
        s_menuPreviousUs = now;
        const int64_t elapsed = now-s_menuStartUs;
        if (elapsed >= (EmblemFadeMs+MenuEntranceMs)*1000)
        {
            s_menuTransition = false;
            s_entrance = MenuEntrance();
            Serial.printf("[开机衔接] 图标淡出=%lu帧，菜单入场=%lu帧，入场耗时=%.2fms，最大帧间隔=%.2fms，红绳起点=%u/%u。\n",
                          (unsigned long)s_fadeFrames, (unsigned long)s_menuFrames,
                          elapsed*.001-EmblemFadeMs, s_menuMaxIntervalUs*.001,
                          s_ropeGrowth[0].count,s_ropeGrowth[1].count);
            return false;
        }
        if (elapsed >= EmblemFadeMs*1000)
        {
            const float ms = s_entranceMs = elapsed*.001f-EmblemFadeMs;
            s_entrance.frame = UIMenuEntrance::Progress(ms,0,UIMenuEntrance::FrameEndMs);
            s_entrance.rope = UIMenuEntrance::Progress(ms,0,UIMenuEntrance::RopeEndMs);
            s_entrance.outline = s_entrance.frame;
            s_entrance.fill = UIMenuEntrance::Progress(ms,UIMenuEntrance::FillStartMs,UIMenuEntrance::FillEndMs);
            s_entrance.text = UIMenuEntrance::Progress(ms,UIMenuEntrance::TextStartMs,MenuEntranceMs);
            for (unsigned strand=0; strand<2; ++strand)
                s_ropeGrowth[strand] = UIMenuEntrance::Rope(s_entranceSeed,strand,ms);
            ++s_menuFrames;
            return false;
        }
        ++s_fadeFrames;
        const unsigned brightness = (unsigned)((1-EntranceProgress(elapsed*.001f,0,EmblemFadeMs))*64+.5f);
        uint16_t row[UIBootArtwork::Width];
        const UIBootArtwork::Frame finalFrame = {UIBootArtwork::FrameCount-1};
        for (int y=0; y<UIBootArtwork::Height; ++y)
        {
            UIBootArtwork::RenderRow(finalFrame,y,row);
            for (int x=0; x<UIBootArtwork::Width; ++x)
            {
                if (!row[x]) continue;
                const uint16_t color = ((((row[x]&0xf81f)*brightness)>>6)&0xf81f) |
                                       ((((row[x]&0x07e0)*brightness)>>6)&0x07e0);
                row[x] = (color>>8)|(color<<8);
            }
            HAL_Sprite_CopyRawRow(y,reinterpret_cast<const uint8_t *>(row),sizeof(row));
        }
        return true;
    }
}
