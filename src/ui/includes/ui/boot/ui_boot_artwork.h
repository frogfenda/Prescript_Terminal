#pragma once
#include <stdint.h>

namespace UIBootArtwork
{
    enum { Width = 428, Height = 142, IntroMs = 3500, CloseMs = 500, FrameCount = 241 };
    struct Frame { unsigned index; };

    void Prepare(Frame &frame, float elapsedSeconds, float closeProgress);
    void RenderRow(const Frame &frame, int y, uint16_t row[Width]);
    void RenderRowSwapped(const Frame &frame, int y, uint16_t row[Width]);
}
