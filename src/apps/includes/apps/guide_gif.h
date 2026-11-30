#pragma once

#include <AnimatedGIF.h>
#include <FS.h>
#include <new>

// One RGB565 canvas survives between GIF frames, including frames with local palettes.
class GuideGif
{
public:
    static void *operator new(size_t bytes, const std::nothrow_t &) noexcept { return ps_calloc(1, bytes); }
    static void operator delete(void *memory) noexcept { free(memory); }
    ~GuideGif();
    bool load(fs::File &file);
    bool decodeFrame();
    bool restart();
    void draw() const;
    bool lastFrame = false;
    uint32_t delayMs = 0;

private:
    static void drawRow(GIFDRAW *row);
    AnimatedGIF decoder_;
    uint8_t *bytes_ = nullptr;
    uint16_t *canvas_ = nullptr;
    uint16_t *previous_ = nullptr;
    int width_ = 0, height_ = 0;
    int left_ = 0, top_ = 0, rectWidth_ = 0, rectHeight_ = 0;
    uint8_t disposal_ = 0;
    uint16_t background_ = 0;
    bool firstRow_ = true;
    bool failed_ = false;
};
