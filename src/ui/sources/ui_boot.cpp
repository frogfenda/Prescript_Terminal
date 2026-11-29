#include "ui/ui_boot.h"
#include "ui/boot/ui_boot_artwork.h"
#include "hal/hal.h"
#include "bsp/bsp_display_nv3007.h"
#include "sys/storage/sys_usb_mode.h"

#include <esp_timer.h>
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
    uint32_t s_menuFrames = 0, s_menuMaxIntervalUs = 0, s_menuMaxComposeUs = 0;
    uint64_t s_menuComposeUs = 0;
    constexpr int MenuTransitionMs = 600;
    constexpr int MenuLiftPixels = 6;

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
        s_menuFrames = s_menuMaxIntervalUs = s_menuMaxComposeUs = 0;
        s_menuComposeUs = 0;
    }

    bool MenuTransitionActive() { return s_menuTransition; }
    void CancelMenuTransition() { s_menuTransition = false; }

    void CompositeMenuFrame()
    {
        if (!s_menuTransition) return;
        const int64_t now = esp_timer_get_time();
        if (!s_menuStartUs) s_menuStartUs = now;
        if (s_menuPreviousUs)
            s_menuMaxIntervalUs = max(s_menuMaxIntervalUs, (uint32_t)(now-s_menuPreviousUs));
        s_menuPreviousUs = now;
        const int64_t elapsed = now-s_menuStartUs;
        if (elapsed >= MenuTransitionMs*1000)
        {
            // Leave this freshly drawn menu untouched, including its bottom rows.
            s_menuTransition = false;
            Serial.printf("[开机衔接] 帧=%lu，时长=%.2fms，最大帧间隔=%.2fms，合成平均=%.2fms，峰值=%.2fms。\n",
                          (unsigned long)s_menuFrames, elapsed*.001,
                          s_menuMaxIntervalUs*.001, s_menuFrames ? s_menuComposeUs*.001/s_menuFrames : 0,
                          s_menuMaxComposeUs*.001);
            return;
        }
        const float t = elapsed / (MenuTransitionMs*1000.0f);
        const float eased = t*t*t*(t*(t*6-15)+10);
        const unsigned amount = (unsigned)(eased*256+.5f), inverse = 256-amount;
        const int lift = (int)(MenuLiftPixels*(1-eased)+.5f);
        uint16_t menuRow[UIBootArtwork::Width], emblemRow[UIBootArtwork::Width];
        const UIBootArtwork::Frame finalFrame = {UIBootArtwork::FrameCount-1};
        // Bottom to top keeps the source rows intact while the menu rises into place.
        // Only two stack rows are used; neither a second screen nor a frozen menu.
        for (int y=UIBootArtwork::Height-1; y>=0; --y)
        {
            if (y >= lift)
            {
                if (!HAL_Sprite_ReadRawRow(y-lift, reinterpret_cast<uint8_t *>(menuRow), sizeof(menuRow)))
                {
                    s_menuTransition = false;
                    return;
                }
            }
            else memset(menuRow, 0, sizeof(menuRow));
            UIBootArtwork::RenderRow(finalFrame, y, emblemRow);
            for (int x=0; x<UIBootArtwork::Width; ++x)
            {
                const uint16_t raw = menuRow[x], menu = (raw>>8)|(raw<<8), emblem = emblemRow[x];
                const unsigned red = ((menu>>11)*amount+(emblem>>11)*inverse)>>8;
                const unsigned green = (((menu>>5)&63)*amount+((emblem>>5)&63)*inverse)>>8;
                const unsigned blue = ((menu&31)*amount+(emblem&31)*inverse)>>8;
                const uint16_t color = (red<<11)|(green<<5)|blue;
                menuRow[x] = (color>>8)|(color<<8);
            }
            HAL_Sprite_CopyRawRow(y, reinterpret_cast<const uint8_t *>(menuRow), sizeof(menuRow));
        }
        const uint32_t composeUs = esp_timer_get_time()-now;
        ++s_menuFrames;
        s_menuComposeUs += composeUs;
        s_menuMaxComposeUs = max(s_menuMaxComposeUs, composeUs);
    }
}
