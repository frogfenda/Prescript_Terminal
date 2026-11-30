#include "apps/guide_gif.h"
#include "bsp/bsp_board.h"
#include "sys/app_manager.h"
#include "sys/resources/sys_resource_io.h"
#include "sys/sys_command_registry.h"
#include "ui/boot/ui_boot_artwork.h"
#include <memory>
#include <new>

namespace
{
    struct MediaPath
    {
        String path;
        bool internal = false;

        bool parse(const char *name)
        {
            const char *relative = nullptr;
            if (!strncmp(name, "fat/", 4)) relative = name + 4;
            else if (!strncmp(name, "little/", 7)) { relative = name + 7; internal = true; }
            else return false;
            if (!*relative || *relative == '/' || strstr(relative, "..") || strchr(relative, '\\') ||
                strchr(relative, ':') || strstr(relative, "//")) return false;
            path = internal ? "/" : "/Resources/";
            return path.concat(relative);
        }
        SysResourcePath resource() const { return {path.c_str(), internal}; }
        bool hasExtension(const char *extension) const
        {
            const char *suffix = strrchr(path.c_str(), '.');
            return suffix && !strcasecmp(suffix, extension);
        }
    };

    struct Visual
    {
        bool emblem = false;
        bool playing = false;
        bool loopToMusic = false;
        uint32_t startMs = 0, nextMs = 0;
        unsigned bootFrame = 0;
        SysLoadedRgb565Asset image;
        bool rawRows = false;
        std::unique_ptr<GuideGif> gif;

        bool load(const char *name, bool animate)
        {
            playing = animate;
            if (!strcmp(name, "rom/boot"))
            {
                emblem = true;
                bootFrame = animate ? 0 : UIBootArtwork::FrameCount - 1;
                return true;
            }
            MediaPath path;
            if (!path.parse(name)) return false;
            fs::File file;
            if (!SysResourceIO::OpenRead(path.resource(), file, "MEDIA")) return false;
            if (path.hasExtension(".gif"))
            {
                gif.reset(new (std::nothrow) GuideGif());
                return gif && gif->load(file);
            }
            if (animate || !path.hasExtension(".bin")) return false;
            const uint16_t w = HAL_Get_Screen_Width(), h = HAL_Get_Screen_Height();
            rawRows = file.size() == size_t(w) * h * 2;
            file.close();
            if (rawRows) return SysResourceIO::LoadRgb565(path.resource(), "MEDIA", w, h, image);
            return SysResourceIO::LoadSquareRgb565(path.resource(), "MEDIA", 1, min(w, h), image);
        }

        void draw() const
        {
            HAL_Sprite_Clear();
            if (emblem)
            {
                UIBootArtwork::Frame frame{bootFrame};
                uint16_t row[UIBootArtwork::Width];
                for (int y = 0; y < UIBootArtwork::Height; ++y)
                {
                    UIBootArtwork::RenderRowSwapped(frame, y, row);
                    HAL_Sprite_CopyRawRow(y, reinterpret_cast<const uint8_t *>(row), sizeof(row));
                }
            }
            else if (gif) gif->draw();
            else if (rawRows)
            {
                for (unsigned y = 0; y < image.height; ++y)
                    HAL_Sprite_CopyRawRow(y, reinterpret_cast<const uint8_t *>(image.pixels + y * image.width),
                                         image.width * 2);
            }
            else HAL_Sprite_PushImage((HAL_Get_Screen_Width() - image.width) / 2,
                                      (HAL_Get_Screen_Height() - image.height) / 2,
                                      image.width, image.height, image.pixels);
            HAL_Screen_Update();
        }

        void start()
        {
            draw();
            startMs = millis();
            nextMs = startMs + (gif ? gif->delayMs : 17);
        }
        void update(uint32_t now)
        {
            if (!playing || int32_t(now - nextMs) < 0) return;
            if (gif)
            {
                const bool decoded = gif->lastFrame ? (loopToMusic && gif->restart()) : gif->decodeFrame();
                if (!decoded) { playing = false; return; }
                nextMs = now + gif->delayMs;
            }
            else
            {
                const uint32_t duration = UIBootArtwork::IntroMs + UIBootArtwork::CloseMs;
                if (loopToMusic && now - startMs >= duration) startMs += ((now - startMs) / duration) * duration;
                const uint32_t elapsed = std::min(now - startMs, duration);
                bootFrame = elapsed * (UIBootArtwork::FrameCount - 1) / duration;
                playing = elapsed < duration;
                nextMs = now + 17;
            }
            draw();
        }
    };

    std::unique_ptr<Visual> visual;
    std::unique_ptr<Visual> previousImage;
    std::unique_ptr<uint8_t, decltype(&free)> previousScreen(nullptr, free);
    std::unique_ptr<SysLoadedAudioAsset> pcm;
    AudioHandle handle = AUDIO_HANDLE_INVALID;
    bool companion = false;
    bool stopping = false;

    bool stopSound()
    {
        // The mixer owns the sample pointer until it confirms the stop, including on queue timeout.
        if (handle && !sysAudio.stopAndWait(&handle, 1, 100))
        {
            stopping = true;
            return false;
        }
        stopping = false;
        companion = false;
        handle = AUDIO_HANDLE_INVALID;
        pcm.reset();
        return true;
    }

    void finishNotice(uint32_t shownAt)
    {
        const uint32_t elapsed = millis() - shownAt;
        if (elapsed < 350) delay(350 - elapsed);
    }

    bool startSound(SysCmdCtx &ctx, const char *name, bool loop, bool paired, uint32_t shownAt = 0)
    {
        MediaPath path;
        if (!path.parse(name) || !path.hasExtension(".wav")) { ctx.error("BAD_MEDIA_PATH"); return false; }
        if (BSP::Board::SilentPeripherals)
        {
            // A muted guide can still advance its visual steps without loading any audio assets.
            return true;
        }
        std::unique_ptr<SysLoadedAudioAsset> next(new (std::nothrow) SysLoadedAudioAsset());
        if (!next || !SysResourceIO::LoadWav(path.resource(), "MEDIA", false, *next))
        {
            ctx.error("WAV_LOAD_FAILED");
            return false;
        }
        if (!stopSound()) { ctx.error("AUDIO_BUSY"); return false; }
        if (paired) finishNotice(shownAt);
        AudioPlayOptions options;
        options.bus = AudioBus::Voice;
        options.loopMode = loop ? AudioLoopMode::Exact : AudioLoopMode::None;
        handle = sysAudio.play(next->clip, options);
        if (!handle) { ctx.error("AUDIO_BUSY"); return false; }
        pcm = std::move(next);
        companion = paired;
        return true;
    }

    void finishAnimation()
    {
        if (previousImage)
        {
            if (companion) stopSound();
            visual = std::move(previousImage);
            visual->draw();
        }
        else appManager.popApp();
    }

    void show(SysCmdCtx &ctx, const SysCmdArgs &args, bool animate)
    {
        uint32_t shownAt = 0;
        if (animate)
        {
            if (!appManager.isCurrent(AppId::GuideMedia))
            {
                const size_t bytes = size_t(HAL_Get_Screen_Width()) * HAL_Get_Screen_Height() * 2;
                previousScreen.reset(static_cast<uint8_t *>(ps_malloc(bytes)));
                if (!HAL_Sprite_ReadRawFrame(previousScreen.get(), bytes))
                {
                    previousScreen.reset();
                    ctx.error("SCREEN_CAPTURE_FAILED");
                    return;
                }
                appManager.push(AppId::GuideMedia);
                if (!appManager.isCurrent(AppId::GuideMedia))
                {
                    previousScreen.reset();
                    ctx.error("PAGE_BUSY");
                    return;
                }
            }
            constexpr const char *message = "接收指令";
            HAL_Sprite_Clear();
            HAL_Screen_ShowLine_Font((HAL_Get_Screen_Width() - HAL_Get_Text_Width_Font(message, HAL_FONT_BODY)) / 2,
                                     (HAL_Get_Screen_Height() - HAL_Get_Font_Line_Height(HAL_FONT_BODY)) / 2,
                                     message, HAL_FONT_BODY, TFT_WHITE);
            HAL_Screen_Update();
            shownAt = millis();
        }
        auto loadFailed = [&]() {
            if (!animate) return;
            if (visual) visual->draw();
            else appManager.popApp();
        };
        std::unique_ptr<Visual> next(new (std::nothrow) Visual());
        if (!next || !next->load(args.str(0), animate)) { ctx.error("VISUAL_LOAD_FAILED"); loadFailed(); return; }
        const bool paired = animate && args.has(1);
        if (paired && !startSound(ctx, args.str(1), false, true, shownAt)) { loadFailed(); return; }
        next->loopToMusic = paired && args.has(2) && !BSP::Board::SilentPeripherals;
        if (!paired && companion && !stopSound()) { ctx.error("AUDIO_BUSY"); loadFailed(); return; }
        if (animate && (!paired || BSP::Board::SilentPeripherals)) finishNotice(shownAt);
        if (!appManager.isCurrent(AppId::GuideMedia)) appManager.launch(AppId::GuideMedia);
        if (animate && visual && !visual->playing) previousImage = std::move(visual);
        if (!animate) previousImage.reset();
        visual = std::move(next);
        appManager.resetIdleTimer();
        visual->start();
        ctx.ok(paired && BSP::Board::SilentPeripherals ? "MUTED" : "OK");
    }

    void showImage(SysCmdCtx &ctx, const SysCmdArgs &args) { show(ctx, args, false); }
    void showAnimation(SysCmdCtx &ctx, const SysCmdArgs &args) { show(ctx, args, true); }
    void playAudio(SysCmdCtx &ctx, const SysCmdArgs &args)
    {
        if (startSound(ctx, args.str(0), args.choice(1) == 1, false))
            ctx.ok(BSP::Board::SilentPeripherals ? "MUTED" : "OK");
    }
    void stop(SysCmdCtx &ctx, const SysCmdArgs &)
    {
        if (!stopSound()) { ctx.error("AUDIO_BUSY"); return; }
        if (appManager.isCurrent(AppId::GuideMedia)) appManager.popApp();
        ctx.ok("OK");
    }

    const SysCmdArgSpec imageArgs[] = {SYS_ARG_STR("image", 1, 160, ARG_TRIM)};
    const SysCmdArgSpec animArgs[] = {
        SYS_ARG_STR("animation", 1, 160, ARG_TRIM), SYS_ARG_STR("soundtrack", 1, 160, ARG_OPTIONAL | ARG_TRIM),
        {"mode", SysCmdArgType::Choice, 0, 0, ARG_OPTIONAL, "LOOP"}};
    const SysCmdArgSpec soundArgs[] = {
        SYS_ARG_STR("wav", 1, 160, ARG_TRIM), {"mode", SysCmdArgType::Choice, 0, 0, ARG_OPTIONAL, "ONCE|LOOP"}};
    const SysCmdSpec commands[] = {
        {"IMAGE", imageArgs, SYS_COUNT_OF(imageArgs), 0, showImage, nullptr},
        {"ANIM", animArgs, SYS_COUNT_OF(animArgs), 0, showAnimation, nullptr},
        {"AUDIO", soundArgs, SYS_COUNT_OF(soundArgs), 0, playAudio, nullptr},
        {"STOP", nullptr, 0, 0, stop, nullptr}};
    const SysCmdGroup group = {"MEDIA", 1, SRC_BLE | SRC_NFC, commands, SYS_COUNT_OF(commands)};

    class GuidePage final : public AppBase
    {
        void onSystemInit() override
        {
            SysCommand_RegisterGroup(&group);
            appManager.registerBackgroundApp(this);
        }
        void onCreate() override {}
        void onResume() override { if (visual) visual->draw(); }
        void onLoop() override
        {
            if (!visual) { appManager.popApp(); return; }
            if (visual->playing)
            {
                appManager.resetIdleTimer();
                if (visual->loopToMusic && (!companion || !sysAudio.isPlaying(handle))) visual->playing = false;
                else visual->update(millis());
                if (!visual->playing) finishAnimation();
            }
        }
        void onBackgroundTick() override
        {
            if (stopping || (handle && !sysAudio.isPlaying(handle))) stopSound();
        }
        void onDestroy() override
        {
            visual.reset();
            previousImage.reset();
            if (previousScreen)
            {
                const size_t rowBytes = HAL_Get_Screen_Width() * 2;
                for (unsigned y = 0; y < HAL_Get_Screen_Height(); ++y)
                    HAL_Sprite_CopyRawRow(y, previousScreen.get() + y * rowBytes, rowBytes);
                previousScreen.reset();
                HAL_Screen_Update();
            }
            if (companion) stopSound();
        }
        void onBackground() override { onDestroy(); }
        void onKnob(int) override {}
        void onKeyShort() override { finishAnimation(); }
        void onKeyLong() override { finishAnimation(); }
    } page;
}

AppBase *appGuideMedia = &page;
