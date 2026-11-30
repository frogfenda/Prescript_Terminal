#include "apps/guide_gif.h"
#include "hal/hal.h"
#include "sys/resources/sys_resource_io.h"
#include <algorithm>
#include <limits.h>

GuideGif::~GuideGif()
{
    free(previous_);
    free(canvas_);
    free(bytes_);
}

bool GuideGif::load(fs::File &file)
{
    const size_t size = file.size();
    if (size < 14 || size > INT_MAX) return false;
    bytes_ = static_cast<uint8_t *>(ps_malloc(size));
    if (!bytes_ || SysResourceIO::ReadFullyCooperatively(file, bytes_, size) != size) return false;
    decoder_.begin(GIF_PALETTE_RGB565_LE);
    if (!decoder_.open(bytes_, size, drawRow)) return false;
    width_ = decoder_.getCanvasWidth();
    height_ = decoder_.getCanvasHeight();
    if (width_ <= 0 || height_ <= 0 || width_ > HAL_Get_Screen_Width() || height_ > HAL_Get_Screen_Height())
        return false;

    if (bytes_[10] & 0x80)
    {
        const unsigned colors = 2u << (bytes_[10] & 7);
        if (13 + 3 * colors > size) return false;
        if (bytes_[11] < colors)
        {
            const uint8_t *rgb = bytes_ + 13 + 3 * bytes_[11];
            background_ = ((rgb[0] & 0xF8) << 8) | ((rgb[1] & 0xFC) << 3) | (rgb[2] >> 3);
        }
    }
    canvas_ = static_cast<uint16_t *>(ps_malloc(width_ * height_ * sizeof(uint16_t)));
    if (!canvas_) return false;
    std::fill_n(canvas_, width_ * height_, background_);
    return decodeFrame();
}

void GuideGif::drawRow(GIFDRAW *row)
{
    auto &gif = *static_cast<GuideGif *>(row->pUser);
    if (gif.failed_) return;
    if (row->iX < 0 || row->iY < 0 || row->iWidth <= 0 || row->iHeight <= 0 ||
        row->iX + row->iWidth > gif.width_ || row->iY + row->iHeight > gif.height_ ||
        row->y < 0 || row->y >= row->iHeight)
    {
        gif.failed_ = true;
        return;
    }
    if (gif.firstRow_)
    {
        gif.firstRow_ = false;
        // Apply the preceding frame's disposal before compositing the next frame.
        if (gif.disposal_ == 2)
        {
            for (int y = 0; y < gif.rectHeight_; ++y)
                std::fill_n(gif.canvas_ + (gif.top_ + y) * gif.width_ + gif.left_,
                            gif.rectWidth_, gif.background_);
        }
        const size_t bytes = gif.width_ * gif.height_ * sizeof(uint16_t);
        if (gif.disposal_ == 3) memcpy(gif.canvas_, gif.previous_, bytes);
        gif.left_ = row->iX;
        gif.top_ = row->iY;
        gif.rectWidth_ = row->iWidth;
        gif.rectHeight_ = row->iHeight;
        gif.disposal_ = row->ucDisposalMethod;
        if (gif.disposal_ == 3)
        {
            if (!gif.previous_) gif.previous_ = static_cast<uint16_t *>(ps_malloc(bytes));
            if (!gif.previous_) { gif.failed_ = true; return; }
            memcpy(gif.previous_, gif.canvas_, bytes);
        }
    }
    uint16_t *dst = gif.canvas_ + (row->iY + row->y) * gif.width_ + row->iX;
    for (int x = 0; x < row->iWidth; ++x)
    {
        const uint8_t color = row->pPixels[x];
        if (!row->ucHasTransparency || color != row->ucTransparent) dst[x] = row->pPalette[color];
    }
}

bool GuideGif::decodeFrame()
{
    firstRow_ = true;
    int delay = 0;
    const int result = decoder_.playFrame(false, &delay, this);
    lastFrame = result <= 0;
    delayMs = std::max(10, delay);
    return result >= 0 && !failed_ && !firstRow_;
}

bool GuideGif::restart()
{
    decoder_.reset();
    disposal_ = 0;
    std::fill_n(canvas_, width_ * height_, background_);
    return decodeFrame();
}

void GuideGif::draw() const
{
    HAL_Sprite_PushImage((HAL_Get_Screen_Width() - width_) / 2, (HAL_Get_Screen_Height() - height_) / 2,
                         width_, height_, canvas_);
}
