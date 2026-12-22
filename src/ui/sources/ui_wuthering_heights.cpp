/*
【模块职责】实现 428×142 长条屏上的“呼啸山庄天台花田”高视角俯视像素场景与风雨物理状态机。
【空间透视与层次】明确区分“观察者所站的高位露台平台”与“下方低洼荒原花田”的高度差，并在哥特塔顶
加入闪烁发光的金枝：
  0. 高地平线暴雨流云与无硬边柔光分叉闪电（抬高天际线，建立俯视高度感）
  1. T 巢远景工业烟囱剪影 + 荒原黑色尖崖与锥形谷雾
  2. 低洼庭院外缘的折角锻铁尖刺围栏（透视折角交代下方平整庭院平面）
  3. 俯视视角下的暗绿花田 + 640 簇星点闪烁紫红石楠花 + 高位露台向下投射的深沉高度落差阴影
  4. 陡斜抬升的高位石质露台平台（可见顶面的石栏杆、透视葫芦柱、俯视汇聚的湿润菱格地砖与落瓣）
  5. 两点透视残破哥特砖石尖塔（顶部受金枝暖光映照、精细交错砖缝与双阶梯尖顶）
  6. 矗立于塔顶的闪烁金枝（分叉金枝轮廓、呼吸闪烁体积金晕、塔顶暖光反照与随风飘散的金尘）
  7. 中/前景翻飞紫红花瓣与随风倾斜的多层暴雨丝
【性能与资源架构】
  1. 使用 256 项整型正弦/开方查找表与纯整型 RGB565 混合，消除渲染热循环中的 sinf/cosf/powf/lroundf。
  2. 流云、低洼花田、露台湿润菱格地砖、石栏扶手与哥特砖塔均按行/跨度写入栈上局部缓冲，
     每次以 HAL_Sprite_PushImage() 批量推送，且自动剔除被露台地面完全遮挡的底层花田像素。
  3. 全部状态使用固定容量紧凑结构，零动态内存分配，不申请额外全屏缓冲。
*/
#include "ui/ui_wuthering_heights.h"

#include <math.h>
#include <stdlib.h>

#include "hal/hal.h"

namespace
{
    constexpr float PI_F = 3.14159265f;
    constexpr float RAD_TO_LUT = 256.0f / (2.0f * PI_F);
    constexpr float MAX_ROLL_DEG = 20.0f;
    constexpr float MAX_PARALLAX_PX = 14.0f;
    constexpr int MAX_ROW_W = 428;

    int16_t g_sin_lut[256] = {};
    uint8_t g_sqrt_lut[257] = {};
    bool g_math_lut_ready = false;

    void EnsureMathLuts()
    {
        if (g_math_lut_ready)
            return;
        for (int i = 0; i < 256; ++i)
        {
            const float a = (float)i * (2.0f * PI_F / 256.0f);
            g_sin_lut[i] = (int16_t)lroundf(sinf(a) * 32767.0f);
        }
        for (int i = 0; i <= 256; ++i)
        {
            g_sqrt_lut[i] = (uint8_t)lroundf(sqrtf((float)i / 256.0f) * 255.0f);
        }
        g_math_lut_ready = true;
    }

    inline int FastRound(float v)
    {
        return (int)(v >= 0.0f ? (v + 0.5f) : (v - 0.5f));
    }

    inline float ClampF(float v, float lo, float hi)
    {
        if (v < lo)
            return lo;
        if (v > hi)
            return hi;
        return v;
    }

    inline int ClampI(int v, int lo, int hi)
    {
        if (v < lo)
            return lo;
        if (v > hi)
            return hi;
        return v;
    }

    inline float LerpF(float a, float b, float t)
    {
        return a + (b - a) * t;
    }

    inline float SmoothStep(float edge0, float edge1, float x)
    {
        const float t = ClampF((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    inline float FastSinRad(float rad)
    {
        const int idx = FastRound(rad * RAD_TO_LUT) & 255;
        return (float)g_sin_lut[idx] * (1.0f / 32767.0f);
    }

    inline float FastCosRad(float rad)
    {
        const int idx = (FastRound(rad * RAD_TO_LUT) + 64) & 255;
        return (float)g_sin_lut[idx] * (1.0f / 32767.0f);
    }

    constexpr uint16_t Rgb565(uint8_t r, uint8_t g, uint8_t b)
    {
        return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    }

    /** 纯整型 RGB565 线性混合（t=0 返回 a，t=255 返回 b），避免热循环中的浮点与 lroundf。 */
    inline uint16_t Blend565U8(uint16_t a, uint16_t b, uint8_t t)
    {
        if (t == 0)
            return a;
        if (t == 255)
            return b;
        const uint32_t inv = 255U - t;
        const uint32_t ar = (a >> 11) & 0x1FU;
        const uint32_t ag = (a >> 5) & 0x3FU;
        const uint32_t ab = a & 0x1FU;
        const uint32_t br = (b >> 11) & 0x1FU;
        const uint32_t bg = (b >> 5) & 0x3FU;
        const uint32_t bb = b & 0x1FU;
        const uint32_t r = (ar * inv + br * t + 128U) >> 8;
        const uint32_t g = (ag * inv + bg * t + 128U) >> 8;
        const uint32_t bl = (ab * inv + bb * t + 128U) >> 8;
        return (uint16_t)((r << 11) | (g << 5) | bl);
    }

    inline uint16_t Blend565(uint16_t a, uint16_t b, float amount)
    {
        if (amount <= 0.0f)
            return a;
        if (amount >= 1.0f)
            return b;
        return Blend565U8(a, b, (uint8_t)(amount * 255.0f + 0.5f));
    }

    inline uint32_t Hash2D(int x, int y)
    {
        uint32_t h = (uint32_t)(x * 374761393 + y * 668265263);
        h = (h ^ (h >> 13)) * 1274126177U;
        return h ^ (h >> 16);
    }

    /** 逐行 2px 条带叠画柔和椭圆光晕（纯整型开方查表），避免矩形光块硬边。 */
    void DrawSoftGlowOval(int cx, int cy, int rx, int ry, uint16_t color, uint8_t peak_alpha)
    {
        if (rx <= 0 || ry <= 0 || peak_alpha == 0)
            return;

        const int ry2 = ry * ry;
        for (int dy = -ry; dy <= ry; dy += 2)
        {
            const int num = ry2 - dy * dy;
            if (num <= 0)
                continue;

            const int r2_q8 = (num << 8) / ry2;
            const int sr = g_sqrt_lut[ClampI(r2_q8, 0, 256)];
            const int hw = (rx * sr + 127) >> 8;
            if (hw <= 0)
                continue;

            const int r2_2 = (r2_q8 * r2_q8) >> 8;
            const int r2_3 = (r2_2 * r2_q8) >> 8;
            const int a_out = (peak_alpha * r2_3 * 123) >> 16;
            if (a_out >= 3)
                HAL_Blend_Rect(cx - hw, cy + dy, hw * 2, 2, color, (uint8_t)(a_out > 255 ? 255 : a_out));

            const int ihw = (hw * 54) / 100;
            const int a_in = (peak_alpha * r2_2 * 143) >> 16;
            if (ihw > 0 && a_in >= 3)
                HAL_Blend_Rect(cx - ihw, cy + dy, ihw * 2, 2, color, (uint8_t)(a_in > 255 ? 255 : a_in));
        }
    }

    // ===== 调色板：黑灰冷褐暴雨夜 × 闪烁紫红石楠花 × 塔顶炽暖金枝 =====
    constexpr uint16_t COL_SKY_TOP = Rgb565(13, 11, 12);
    constexpr uint16_t COL_SKY_MID = Rgb565(30, 25, 25);
    constexpr uint16_t COL_SKY_HORIZON = Rgb565(58, 50, 46);
    constexpr uint16_t COL_CLOUD_DARK = Rgb565(18, 15, 16);
    constexpr uint16_t COL_CLOUD_MID = Rgb565(44, 38, 36);
    constexpr uint16_t COL_CLOUD_EDGE = Rgb565(82, 74, 68);
    constexpr uint16_t COL_LIGHTNING_BOLT = Rgb565(240, 228, 255);
    constexpr uint16_t COL_LIGHTNING_GLOW = Rgb565(176, 156, 206);

    constexpr uint16_t COL_CITY_FAR = Rgb565(34, 29, 27);
    constexpr uint16_t COL_CITY_NEAR = Rgb565(23, 19, 18);
    constexpr uint16_t COL_CRAG_DARK = Rgb565(15, 12, 13);
    constexpr uint16_t COL_CRAG_RIM = Rgb565(52, 46, 44);
    constexpr uint16_t COL_MIST_GHOST = Rgb565(110, 104, 100);

    constexpr uint16_t COL_IRON_DARK = Rgb565(16, 14, 14);
    constexpr uint16_t COL_IRON_RIM = Rgb565(82, 76, 72);

    constexpr uint16_t COL_MEADOW_DEEP = Rgb565(16, 15, 11);
    constexpr uint16_t COL_MEADOW_MID = Rgb565(30, 27, 17);
    constexpr uint16_t COL_MEADOW_LIGHT = Rgb565(46, 40, 24);
    constexpr uint16_t COL_GRASS_DARK = Rgb565(22, 20, 13);
    constexpr uint16_t COL_GRASS_OLIVE = Rgb565(54, 47, 27);
    constexpr uint16_t COL_DROP_SHADOW = Rgb565(8, 6, 8);

    // 紫红石楠花五阶星光色阶
    constexpr uint16_t COL_HEATHER_DEEP = Rgb565(86, 18, 66);
    constexpr uint16_t COL_HEATHER_MID = Rgb565(166, 36, 118);
    constexpr uint16_t COL_HEATHER_BRIGHT = Rgb565(232, 74, 176);
    constexpr uint16_t COL_HEATHER_SPARK = Rgb565(255, 178, 234);
    constexpr uint16_t COL_HEATHER_STAR = Rgb565(255, 232, 248);

    constexpr uint16_t COL_PETAL_DARK = Rgb565(146, 28, 102);
    constexpr uint16_t COL_PETAL_BRIGHT = Rgb565(238, 74, 178);
    constexpr uint16_t COL_PETAL_HIGHLIGHT = Rgb565(255, 166, 226);

    // 金枝圣光色阶（暗琥珀 → 炽金 → 白金芯）
    constexpr uint16_t COL_BOUGH_AMBER = Rgb565(212, 132, 28);
    constexpr uint16_t COL_BOUGH_GOLD = Rgb565(255, 208, 86);
    constexpr uint16_t COL_BOUGH_CORE = Rgb565(255, 248, 204);
    constexpr uint16_t COL_BOUGH_WHITE = Rgb565(255, 254, 236);

    constexpr uint16_t COL_STONE_SHADOW = Rgb565(16, 13, 13);
    constexpr uint16_t COL_STONE_DARK = Rgb565(34, 29, 27);
    constexpr uint16_t COL_STONE_MID = Rgb565(60, 52, 47);
    constexpr uint16_t COL_STONE_LIGHT = Rgb565(98, 88, 79);
    constexpr uint16_t COL_STONE_WET_RIM = Rgb565(146, 136, 126);

    constexpr uint16_t COL_TILE_DARK = Rgb565(17, 14, 14);
    constexpr uint16_t COL_TILE_MID = Rgb565(31, 26, 25);
    constexpr uint16_t COL_TILE_GROUT = Rgb565(56, 49, 45);

    constexpr uint16_t COL_RAIN_FAR = Rgb565(64, 58, 56);
    constexpr uint16_t COL_RAIN_MID = Rgb565(100, 94, 92);
    constexpr uint16_t COL_RAIN_NEAR = Rgb565(150, 144, 148);
}

uint32_t UIWutheringHeights::nextRand()
{
    rng_state_ ^= rng_state_ << 13;
    rng_state_ ^= rng_state_ >> 17;
    rng_state_ ^= rng_state_ << 5;
    return rng_state_;
}

float UIWutheringHeights::nextRandUnit()
{
    return (float)(nextRand() & 0xFFFFU) / 65535.0f;
}

int UIWutheringHeights::balustradeTopY(int x, float px) const
{
    // 高位露台俯视斜栏杆：左下靠近镜头(y≈123)，向右上方陡斜抬升至(x=428, y≈63)，
    // 在画面右下方腾出宽阔的石砖露台平面，清晰建立“人站在高台俯看低洼花田”的空间关系。
    const float sx = (float)x + px * 0.96f;
    return FastRound(123.0f - sx * 0.140f);
}

int UIWutheringHeights::ironFenceTopY(int x, float px) const
{
    // 下方低洼花田外缘的锻铁围栏：从左中(y≈49)斜向远角(x≈300, y≈39)，再折向右下方(x=428, y≈54)，
    // 这个俯视折角让低洼庭院呈现出清晰的水平地面透视，而非竖直贴纸。
    const float sx = (float)x + px * 0.56f;
    if (sx < 296.0f)
    {
        const float u = ClampF(sx * (1.0f / 296.0f), 0.0f, 1.0f);
        return FastRound(49.0f - 10.0f * u);
    }
    const float u = ClampF((sx - 296.0f) * (1.0f / 132.0f), 0.0f, 1.0f);
    return FastRound(39.0f + 15.0f * u);
}

void UIWutheringHeights::initStaticScenery()
{
    const int w = width_ > 0 ? width_ : 428;

    // 1. 高地平线远景 T 巢工业天际线（更纤细紧凑，强化高位俯视感）
    for (int i = 0; i < SKYLINE_BARS; ++i)
    {
        SkylineBuilding &b = skyline_[i];
        b.x = (int16_t)((i * (w + 36)) / SKYLINE_BARS - 18);
        b.w = (uint8_t)(5 + (nextRand() % 7));
        b.h = (uint8_t)(4 + (nextRand() % 10));
        if ((nextRand() % 10) < 6)
        {
            b.chimney_h = (uint8_t)(6 + (nextRand() % 12));
            b.chimney_off = (uint8_t)(1 + (nextRand() % (b.w > 2 ? b.w - 2 : 1)));
        }
        else
        {
            b.chimney_h = 0;
            b.chimney_off = 0;
        }
    }

    // 2. 荒原左侧尖峭黑崖（坐落在高地平线下的低谷雾带之上）
    constexpr int16_t CRAG_X[CRAG_COUNT] = {10, 32, 60, 84, 114, 144, 174, 210};
    constexpr uint8_t CRAG_H[CRAG_COUNT] = {16, 22, 15, 26, 13, 18, 21, 12};
    constexpr uint8_t CRAG_W[CRAG_COUNT] = {8, 9, 7, 11, 7, 8, 9, 7};
    for (int i = 0; i < CRAG_COUNT; ++i)
    {
        crags_[i].x = CRAG_X[i];
        crags_[i].h = CRAG_H[i];
        crags_[i].half_w = CRAG_W[i];
        crags_[i].mist_w = (uint8_t)(CRAG_W[i] + 8);
    }

    // 3. 640 簇俯视低洼花田中的星点闪烁紫红石楠花
    for (int i = 0; i < FLOWER_COUNT; ++i)
    {
        HeatherFlower &fl = flowers_[i];
        float fx = 0.0f;
        float fy = 0.0f;
        if (i < (FLOWER_COUNT * 86) / 100)
        {
            const int drift_id = i % 5;
            const float u = nextRandUnit();
            const float spread = (nextRandUnit() + nextRandUnit() - 1.0f);
            if (drift_id == 0)
            {
                fx = LerpF(-8.0f, 240.0f, u);
                fy = LerpF(98.0f, 68.0f, u) + sinf(u * 8.5f) * 5.0f + spread * 14.0f;
            }
            else if (drift_id == 1)
            {
                fx = LerpF(-6.0f, 424.0f, u);
                fy = LerpF(78.0f, 56.0f, u) + sinf(u * 11.0f + 1.1f) * 4.0f + spread * 11.5f;
            }
            else if (drift_id == 2)
            {
                fx = LerpF(4.0f, 418.0f, u);
                const float fence_y = (fx < 296.0f) ? LerpF(55.0f, 46.0f, fx / 296.0f)
                                                    : LerpF(46.0f, 59.0f, (fx - 296.0f) / 132.0f);
                fy = fence_y + LerpF(2.0f, 12.0f, nextRandUnit());
            }
            else if (drift_id == 3)
            {
                fx = LerpF(0.0f, 385.0f, u);
                const float rail_y = 123.0f - fx * 0.140f;
                fy = rail_y + LerpF(-12.0f, 10.0f, nextRandUnit());
            }
            else
            {
                fx = LerpF(6.0f, 255.0f, u);
                fy = LerpF(87.0f, 60.0f, u) + cosf(u * 7.2f) * 5.0f + spread * 10.5f;
            }
        }
        else
        {
            fx = LerpF(-8.0f, (float)w + 8.0f, nextRandUnit());
            const float fence_y = (fx < 296.0f) ? LerpF(55.0f, 46.0f, ClampF(fx / 296.0f, 0.0f, 1.0f))
                                                : LerpF(46.0f, 60.0f, ClampF((fx - 296.0f) / 132.0f, 0.0f, 1.0f));
            const float max_y = 135.0f - fx * 0.140f;
            fy = LerpF(fence_y + 1.0f, max_y, nextRandUnit());
        }

        const float fence_min = (fx < 296.0f) ? LerpF(54.0f, 45.0f, ClampF(fx / 296.0f, 0.0f, 1.0f))
                                              : LerpF(45.0f, 59.0f, ClampF((fx - 296.0f) / 132.0f, 0.0f, 1.0f));
        const float max_meadow = 136.0f - fx * 0.140f;
        fy = ClampF(fy, fence_min, max_meadow);

        fl.x = (int16_t)FastRound(fx);
        fl.y = (int16_t)FastRound(fy);

        const float norm_d = ClampF((fy - fence_min) / (max_meadow - fence_min + 1.0f), 0.0f, 1.0f);
        fl.depth = (norm_d < 0.36f) ? 0 : (norm_d < 0.74f ? 1 : 2);
        fl.hue = (uint8_t)(nextRand() & 3U);
        fl.phase = (uint8_t)(nextRand() & 0xFFU);
        fl.speed = (uint8_t)(2 + (nextRand() % 5));
        if (fl.depth == 0)
            fl.size = 1;
        else if (fl.depth == 1)
            fl.size = ((nextRand() % 3) == 0) ? 2 : 1;
        else
            fl.size = ((nextRand() % 5) == 0) ? 3 : (((nextRand() % 2) == 0) ? 2 : 1);
    }

    // 4. 180 簇低洼荒原细草叶
    for (int i = 0; i < GRASS_COUNT; ++i)
    {
        GrassTuft &g = grasses_[i];
        const float gx = LerpF(0.0f, (float)w, nextRandUnit());
        const float min_y = (gx < 296.0f) ? LerpF(55.0f, 46.0f, gx / 296.0f)
                                          : LerpF(46.0f, 60.0f, (gx - 296.0f) / 132.0f);
        const float max_y = 130.0f - gx * 0.140f;
        const float gy = LerpF(min_y, max_y, nextRandUnit());
        g.x = (int16_t)FastRound(gx);
        g.y = (int16_t)FastRound(gy);
        g.h = (uint8_t)(2 + FastRound(((gy - min_y) / (max_y - min_y + 1.0f)) * 4.0f));
        g.tone = (uint8_t)(nextRand() & 1U);
    }
}

void UIWutheringHeights::respawnPetal(int idx, bool random_pos, bool from_meadow)
{
    Petal &p = petals_[idx];
    const float w = (float)(width_ > 0 ? width_ : 428);
    const float h = (float)(height_ > 0 ? height_ : 142);

    p.depth = (uint8_t)((idx % 6 == 0) ? 2 : ((idx % 3 == 0) ? 0 : 1));
    p.hue = (uint8_t)(nextRand() % 3);
    p.phase = nextRandUnit() * 6.28318f;
    p.spin = LerpF(2.8f, 6.4f, nextRandUnit());

    if (from_meadow)
    {
        p.x = LerpF(10.0f, w * 0.72f, nextRandUnit());
        p.y = LerpF(58.0f, 102.0f, nextRandUnit());
        p.vx = gust_dir_ * LerpF(55.0f, 125.0f, nextRandUnit());
        p.vy = LerpF(-50.0f, -16.0f, nextRandUnit());
        return;
    }

    if (random_pos)
    {
        p.x = LerpF(-10.0f, w + 10.0f, nextRandUnit());
        p.y = LerpF(-8.0f, h - 6.0f, nextRandUnit());
    }
    else
    {
        if (nextRandUnit() < 0.65f)
        {
            p.x = (wind_x_ <= 0.0f) ? (w + LerpF(2.0f, 18.0f, nextRandUnit())) : -LerpF(2.0f, 18.0f, nextRandUnit());
            p.y = LerpF(4.0f, h * 0.85f, nextRandUnit());
        }
        else
        {
            p.x = LerpF(0.0f, w, nextRandUnit());
            p.y = -LerpF(2.0f, 12.0f, nextRandUnit());
        }
    }
    const float depth_mul = (p.depth == 0) ? 0.65f : (p.depth == 1 ? 1.0f : 1.38f);
    p.vx = (wind_x_ * 68.0f + LerpF(-14.0f, 14.0f, nextRandUnit())) * depth_mul;
    p.vy = LerpF(12.0f, 34.0f, nextRandUnit()) * depth_mul;
}

void UIWutheringHeights::respawnRain(int idx, bool random_y)
{
    RainDrop &r = rains_[idx];
    const float w = (float)(width_ > 0 ? width_ : 428);
    const float h = (float)(height_ > 0 ? height_ : 142);

    r.layer = (uint8_t)(idx < 20 ? 0 : (idx < 42 ? 1 : 2));
    r.x = LerpF(-40.0f, w + 40.0f, nextRandUnit());
    r.y = random_y ? LerpF(-16.0f, h, nextRandUnit()) : -LerpF(4.0f, 24.0f, nextRandUnit());
    if (r.layer == 0)
    {
        r.speed = LerpF(125.0f, 165.0f, nextRandUnit());
        r.length = (uint8_t)(6 + (nextRand() % 4));
    }
    else if (r.layer == 1)
    {
        r.speed = LerpF(185.0f, 235.0f, nextRandUnit());
        r.length = (uint8_t)(9 + (nextRand() % 5));
    }
    else
    {
        r.speed = LerpF(245.0f, 315.0f, nextRandUnit());
        r.length = (uint8_t)(13 + (nextRand() % 7));
    }
}

void UIWutheringHeights::respawnBoughMote(int idx, bool random_life)
{
    BoughMote &m = bough_motes_[idx];
    m.x = 274.0f + LerpF(-13.0f, 13.0f, nextRandUnit());
    m.y = LerpF(12.0f, 38.0f, nextRandUnit());
    m.vx = LerpF(-5.0f, 5.0f, nextRandUnit());
    m.vy = LerpF(-18.0f, -6.0f, nextRandUnit());
    m.phase = nextRandUnit() * 6.28318f;
    m.max_life = LerpF(0.65f, 1.65f, nextRandUnit());
    m.life = random_life ? LerpF(0.1f, m.max_life, nextRandUnit()) : m.max_life;
}

void UIWutheringHeights::reset(int width, int height, uint32_t seed)
{
    EnsureMathLuts();
    width_ = width > 0 ? width : 0;
    height_ = height > 0 ? height : 0;
    rng_state_ = seed != 0 ? seed : 0x6E47B091UL;

    time_seconds_ = 0.0f;
    storm_ = 0.45f;
    filtered_roll_deg_ = 0.0f;
    parallax_px_ = 0.0f;
    wind_x_ = -0.38f;
    gust_energy_ = 0.0f;
    gust_dir_ = -1.0f;

    lightning_flash_ = 0.0f;
    next_lightning_in_ = 3.8f;
    lightning_stage_ = 0;
    lightning_stage_timer_ = 0.0f;
    lightning_x_ = 112;
    lightning_seed_ = 1;

    initStaticScenery();

    for (int i = 0; i < PETAL_COUNT; ++i)
        respawnPetal(i, true, false);
    for (int i = 0; i < RAIN_COUNT; ++i)
        respawnRain(i, true);
    for (int i = 0; i < BOUGH_MOTE_COUNT; ++i)
        respawnBoughMote(i, true);
}

void UIWutheringHeights::triggerLightning()
{
    lightning_stage_ = 1;
    lightning_stage_timer_ = 0.085f;
    lightning_flash_ = 1.0f;
    lightning_seed_ = nextRand();
    lightning_x_ = (int16_t)(52 + (nextRand() % 165));
}

void UIWutheringHeights::triggerWindGust(float direction_sign)
{
    gust_dir_ = (direction_sign >= 0.0f) ? 1.0f : -1.0f;
    gust_energy_ = 1.0f;
    for (int i = 0; i < PETAL_COUNT; i += 3)
        respawnPetal(i, false, true);
}

UIWutheringEvents UIWutheringHeights::update(float dt_seconds, const UIWutheringFrameInput &input)
{
    UIWutheringEvents events = {};
    if (width_ <= 0 || height_ <= 0)
        return events;

    EnsureMathLuts();
    const float dt = ClampF(dt_seconds, 0.001f, 0.060f);
    time_seconds_ += dt;

    const float target_roll = input.motion.valid ? ClampF(input.motion.roll_deg, -MAX_ROLL_DEG, MAX_ROLL_DEG) : 0.0f;
    filtered_roll_deg_ += (target_roll - filtered_roll_deg_) * ClampF(dt * 5.8f, 0.0f, 1.0f);
    parallax_px_ = (filtered_roll_deg_ / MAX_ROLL_DEG) * MAX_PARALLAX_PX;

    const float target_storm = ClampF(input.target_storm, 0.0f, 1.0f);
    storm_ += (target_storm - storm_) * ClampF(dt * 2.4f, 0.0f, 1.0f);

    if (input.motion.valid && fabsf(input.motion.lateral_accel_g) > 0.55f && gust_energy_ < 0.25f)
    {
        triggerWindGust(input.motion.lateral_accel_g >= 0.0f ? 1.0f : -1.0f);
        events.gust_triggered = true;
    }

    gust_energy_ = ClampF(gust_energy_ - dt * 0.62f, 0.0f, 1.0f);

    const float ambient_wind = LerpF(-0.22f, -0.78f, storm_) + FastSinRad(time_seconds_ * 0.95f) * 0.14f;
    const float tilt_wind = -(filtered_roll_deg_ / MAX_ROLL_DEG) * 0.95f;
    const float target_wind = ClampF(ambient_wind + tilt_wind + gust_dir_ * gust_energy_ * 0.95f, -1.65f, 1.65f);
    wind_x_ += (target_wind - wind_x_) * ClampF(dt * 4.2f, 0.0f, 1.0f);

    if (lightning_stage_ == 1)
    {
        lightning_stage_timer_ -= dt;
        lightning_flash_ = ClampF(lightning_stage_timer_ / 0.085f, 0.25f, 1.0f);
        if (lightning_stage_timer_ <= 0.0f)
        {
            if ((lightning_seed_ & 3U) != 0)
            {
                lightning_stage_ = 2;
                lightning_stage_timer_ = 0.055f;
                lightning_flash_ = 0.12f;
            }
            else
            {
                lightning_stage_ = 0;
                lightning_flash_ = 0.0f;
            }
        }
    }
    else if (lightning_stage_ == 2)
    {
        lightning_stage_timer_ -= dt;
        if (lightning_stage_timer_ <= 0.0f)
        {
            lightning_stage_ = 3;
            lightning_stage_timer_ = 0.11f;
            lightning_flash_ = 0.68f;
        }
    }
    else if (lightning_stage_ == 3)
    {
        lightning_stage_timer_ -= dt;
        lightning_flash_ = ClampF((lightning_stage_timer_ / 0.11f) * 0.68f, 0.0f, 0.68f);
        if (lightning_stage_timer_ <= 0.0f)
        {
            lightning_stage_ = 0;
            lightning_flash_ = 0.0f;
        }
    }
    else
    {
        next_lightning_in_ -= dt * LerpF(0.25f, 1.45f, storm_);
        if (next_lightning_in_ <= 0.0f && storm_ > 0.28f)
        {
            triggerLightning();
            events.lightning_triggered = true;
            next_lightning_in_ = LerpF(2.8f, 6.5f, nextRandUnit());
        }
    }

    const float w = (float)width_;
    const float h = (float)height_;
    const float petal_vy_base = LerpF(12.0f, 28.0f, storm_);
    const float petal_vx_k = ClampF(dt * 3.0f, 0.0f, 1.0f);
    const float petal_vy_k = ClampF(dt * 2.8f, 0.0f, 1.0f);
    for (int i = 0; i < PETAL_COUNT; ++i)
    {
        Petal &p = petals_[i];
        const float depth_mul = (p.depth == 0) ? 0.65f : (p.depth == 1 ? 1.0f : 1.38f);
        const float target_vx = wind_x_ * 78.0f * depth_mul;
        const float flutter = FastSinRad(time_seconds_ * p.spin + p.phase);
        const float target_vy = petal_vy_base * depth_mul + flutter * 14.0f;

        p.vx += (target_vx - p.vx) * petal_vx_k;
        p.vy += (target_vy - p.vy) * petal_vy_k;
        p.x += p.vx * dt;
        p.y += p.vy * dt;

        if (p.x < -24.0f || p.x > w + 24.0f || p.y < -26.0f || p.y > h + 16.0f)
            respawnPetal(i, false, false);
    }

    const float rain_vx = wind_x_ * 120.0f;
    const float storm_speed = LerpF(0.75f, 1.35f, storm_);
    for (int i = 0; i < RAIN_COUNT; ++i)
    {
        RainDrop &r = rains_[i];
        const float layer_wind = (r.layer == 0) ? 0.55f : (r.layer == 1 ? 0.85f : 1.15f);
        r.x += rain_vx * layer_wind * dt;
        r.y += r.speed * storm_speed * dt;
        if (r.y > h + 18.0f || r.x < -55.0f || r.x > w + 55.0f)
            respawnRain(i, false);
    }

    for (int i = 0; i < BOUGH_MOTE_COUNT; ++i)
    {
        BoughMote &m = bough_motes_[i];
        m.life -= dt;
        m.x += (m.vx + wind_x_ * 22.0f + FastSinRad(time_seconds_ * 4.0f + m.phase) * 4.0f) * dt;
        m.y += m.vy * dt;
        if (m.life <= 0.0f || m.y < -4.0f)
            respawnBoughMote(i, false);
    }

    events.current_storm = storm_;
    events.wind_strength = ClampF(wind_x_, -1.0f, 1.0f);
    return events;
}

void UIWutheringHeights::drawStormSkyAndLightning(float flash, float px) const
{
    const int w = width_ > MAX_ROW_W ? MAX_ROW_W : width_;
    constexpr int SKY_H = 44;
    const uint16_t top_c = Blend565(COL_SKY_TOP, COL_CLOUD_MID, flash * 0.45f);
    const uint16_t mid_c = Blend565(COL_SKY_MID, COL_LIGHTNING_GLOW, flash * 0.36f);
    const uint16_t hor_c = Blend565(COL_SKY_HORIZON, COL_LIGHTNING_GLOW, flash * 0.52f);

    // 1. 顶部 24 行：把天幕渐变与横向流云合并为单遍行缓冲，每行一次 HAL_Sprite_PushImage，
    //    并通过 16.16 定点相位步进查正弦表，彻底消除 ~10,000 次/帧的三角函数与碎片矩形调用。
    const float cloud_drift = time_seconds_ * (wind_x_ * 8.5f - 2.4f) - px * 0.18f;
    const uint16_t c_dark = Blend565(COL_CLOUD_DARK, COL_CLOUD_MID, flash * 0.34f);
    const uint16_t c_edge = Blend565(COL_CLOUD_EDGE, COL_LIGHTNING_BOLT, flash * 0.56f);
    const uint8_t edge_alpha = (uint8_t)ClampI(FastRound(46.0f + flash * 108.0f), 0, 255);

    constexpr int32_t STEP1 = 120158; // 0.015 * 3 * (256 / 2pi) * 65536
    constexpr int32_t STEP2 = 312410; // 0.039 * 3 * (256 / 2pi) * 65536
    constexpr int32_t STEP3 = 656864; // 0.082 * 3 * (256 / 2pi) * 65536
    const int32_t base_p1 = FastRound(-cloud_drift * 0.015f * RAD_TO_LUT * 65536.0f);
    const int32_t base_p2 = FastRound(-cloud_drift * 0.039f * RAD_TO_LUT * 65536.0f);
    const int32_t base_p3 = FastRound(-cloud_drift * 0.082f * RAD_TO_LUT * 65536.0f);
    constexpr int32_t YSTEP1 = 293720; // 0.11 * (256 / 2pi) * 65536
    constexpr int32_t YSTEP2 = 640844; // 0.24 * (256 / 2pi) * 65536
    constexpr int32_t YSTEP3 = 453931; // 0.17 * (256 / 2pi) * 65536

    uint16_t row_buf[MAX_ROW_W];
    for (int y = 0; y < 24; ++y)
    {
        const uint8_t t = (uint8_t)((y * 255) / 24);
        const uint16_t sky_c = Blend565U8(top_c, mid_c, t);
        const uint16_t edge_mix = Blend565U8(sky_c, c_edge, edge_alpha);

        // density = (n1*0.48 + n2*0.34 + n3*0.18) - (y/24)*0.58，在 Q15 整数域判定。
        const int ny_bias_q15 = (y * 19005) / 24;
        const int th_dark = 7209 + ny_bias_q15;
        const int th_edge = 1311 + ny_bias_q15;

        int32_t p1 = base_p1 + y * YSTEP1;
        int32_t p2 = base_p2 - y * YSTEP2;
        int32_t p3 = base_p3 + y * YSTEP3;

        for (int x = 0; x < w; x += 3)
        {
            const int n1 = g_sin_lut[(p1 >> 16) & 255];
            const int n2 = g_sin_lut[((p2 >> 16) + 64) & 255];
            const int n3 = g_sin_lut[(p3 >> 16) & 255];
            const int dens = (n1 * 123 + n2 * 87 + n3 * 46) >> 8;

            uint16_t c = sky_c;
            if (dens > th_dark)
            {
                c = c_dark;
            }
            else if (dens > th_edge && ((Hash2D(x >> 1, y) & 3U) == 0))
            {
                c = edge_mix;
            }

            row_buf[x] = c;
            if (x + 1 < w)
                row_buf[x + 1] = c;
            if (x + 2 < w)
                row_buf[x + 2] = c;

            p1 += STEP1;
            p2 += STEP2;
            p3 += STEP3;
        }
        HAL_Sprite_PushImage(0, y, w, 1, row_buf);
    }

    // 2. 下半段低空天际渐变（20 行纯色横带）+ 远景铁栏背后的暗夜底色（确保全屏 100% 像素覆写，无需外部清屏）
    for (int y = 24; y < SKY_H; ++y)
    {
        const uint8_t t = (uint8_t)(((y - 24) * 255) / (SKY_H - 24));
        HAL_Fill_Rect(0, y, w, 1, Blend565U8(mid_c, hor_c, t));
    }
    HAL_Fill_Rect(0, SKY_H, w, 18, 0x0000);

    // 3. 分叉雷电（无矩形硬边，柔和照亮天际与远山）
    if (flash > 0.14f)
    {
        const int bx = lightning_x_ - FastRound(px * 0.28f);
        for (int y = 0; y < 42; y += 2)
        {
            const float ny = (float)y * (1.0f / 42.0f);
            const float v_fade = 1.0f - ny * 0.42f;
            const int hw1 = FastRound(90.0f - 42.0f * ny);
            const int hw2 = FastRound(42.0f - 22.0f * ny);
            const int hw3 = FastRound(16.0f - 9.0f * ny);
            HAL_Blend_Rect(bx - hw1, y, hw1 * 2, 2, COL_LIGHTNING_GLOW, (uint8_t)FastRound(flash * v_fade * 34.0f));
            HAL_Blend_Rect(bx - hw2, y, hw2 * 2, 2, COL_LIGHTNING_GLOW, (uint8_t)FastRound(flash * v_fade * 46.0f));
            HAL_Blend_Rect(bx - hw3, y, hw3 * 2, 2, COL_LIGHTNING_BOLT, (uint8_t)FastRound(flash * v_fade * 64.0f));
        }

        int cur_x = bx;
        int cur_y = 0;
        uint32_t s = lightning_seed_ | 1U;
        for (int seg = 0; seg < 5; ++seg)
        {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            const int nx = cur_x + ((int)(s % 17) - 8);
            const int ny = cur_y + 6 + (int)(s % 4);
            HAL_Draw_Line(cur_x, cur_y, nx, ny, COL_LIGHTNING_BOLT);
            HAL_Draw_Line(cur_x + 1, cur_y, nx + 1, ny, COL_LIGHTNING_GLOW);
            if (seg == 2 || seg == 3)
            {
                const int dir = (seg == 2) ? -1 : 1;
                HAL_Draw_Line(nx, ny, nx + dir * 13, ny + 8, COL_LIGHTNING_GLOW);
                HAL_Draw_Line(nx + dir * 13, ny + 8, nx + dir * 20, ny + 13, COL_CLOUD_EDGE);
            }
            cur_x = nx;
            cur_y = ny;
        }
    }
}

void UIWutheringHeights::drawIndustrialSkylineAndCrags(float flash, float px) const
{
    const int horizon_y = 33;
    const int shift_city = -FastRound(px * 0.30f);
    const uint16_t city_far = Blend565(COL_CITY_FAR, COL_CLOUD_EDGE, flash * 0.25f);
    const uint16_t city_near = Blend565(COL_CITY_NEAR, COL_CLOUD_MID, flash * 0.20f);

    for (int i = 0; i < SKYLINE_BARS; ++i)
    {
        const SkylineBuilding &b = skyline_[i];
        const int bx = b.x + shift_city;
        const uint16_t c = (i & 1) ? city_near : city_far;
        HAL_Fill_Rect(bx, horizon_y - b.h, b.w, b.h + 14, c);
        if (b.chimney_h > 0)
        {
            const int cx = bx + b.chimney_off;
            HAL_Draw_Line(cx, horizon_y - b.h - b.chimney_h, cx, horizon_y - b.h, c);
            if ((i % 3) == 0)
                HAL_Draw_Line(cx + 1, horizon_y - b.h - b.chimney_h + 2, cx + 1, horizon_y - b.h, city_far);
        }
    }

    HAL_Blend_Rect(0, horizon_y - 3, width_, 12, COL_MIST_GHOST, (uint8_t)FastRound(44.0f + flash * 42.0f));
    HAL_Blend_Rect(0, horizon_y + 3, width_, 11, COL_MIST_GHOST, (uint8_t)FastRound(30.0f + flash * 30.0f));

    const int shift_crag = -FastRound(px * 0.44f);
    const uint16_t crag_c = Blend565(COL_CRAG_DARK, COL_CRAG_RIM, flash * 0.16f);
    const uint16_t crag_rim = Blend565(COL_CRAG_RIM, COL_LIGHTNING_BOLT, flash * 0.42f);
    const int base_y = 46;
    const int flash_mist = FastRound(flash * 30.0f);

    for (int i = 0; i < CRAG_COUNT; ++i)
    {
        const CragPeak &p = crags_[i];
        const int cx = p.x + shift_crag;
        for (int dy = 0; dy < 14; dy += 2)
        {
            const int mw = 3 + ((p.mist_w - 3) * dy) / 14;
            const uint8_t ma = (uint8_t)(16 + (44 * dy) / 14 + flash_mist);
            HAL_Blend_Rect(cx + p.half_w - mw / 2, base_y - 14 + dy, mw, 2, COL_MIST_GHOST, ma);
        }
        HAL_Fill_Triangle(cx, base_y - p.h, cx - p.half_w, base_y, cx + p.half_w, base_y, crag_c);
        HAL_Draw_Line(cx, base_y - p.h, cx - p.half_w + 1, base_y, crag_rim);
    }
}

void UIWutheringHeights::drawIronFence(float flash, float px) const
{
    const int shift = -FastRound(px * 0.56f);
    const uint16_t iron = COL_IRON_DARK;
    const uint16_t rim = Blend565(COL_IRON_RIM, COL_LIGHTNING_BOLT, flash * 0.48f);

    int prev_x = -8;
    int prev_y = ironFenceTopY(-8, px);
    for (int x = 0; x <= width_ + 8; x += 4)
    {
        const int draw_x = x + (shift & 3);
        const int top_y = ironFenceTopY(draw_x, px);
        const int bot_y = top_y + 10;

        HAL_Draw_Line(draw_x, top_y, draw_x, bot_y, iron);
        if ((x & 7) == 0)
            HAL_Draw_Pixel(draw_x, top_y - 1, rim);
        if ((x % 32) == 0)
        {
            HAL_Fill_Rect(draw_x - 1, top_y - 2, 2, 13, iron);
            HAL_Draw_Pixel(draw_x - 1, top_y - 2, rim);
        }
        HAL_Draw_Line(prev_x, prev_y + 2, draw_x, top_y + 2, iron);
        HAL_Draw_Line(prev_x, prev_y + 7, draw_x, top_y + 7, iron);
        prev_x = draw_x;
        prev_y = top_y;
    }
}

void UIWutheringHeights::drawMeadowAndTwinklingFlowers(float flash, float px) const
{
    const int w = width_ > MAX_ROW_W ? MAX_ROW_W : width_;
    const int h = height_;
    const int shift_meadow = -FastRound(px * 0.68f);
    const int rail_b_fp = FastRound((123.0f - px * 0.96f * 0.140f) * 256.0f);
    auto fastRailY = [rail_b_fp](int x) -> int
    {
        return (rail_b_fp - x * 36 + 128) >> 8;
    };

    // 1. 低洼荒原花田基底：改为行主序批量 HAL_Sprite_PushImage，并直接剔除被露台石砖完全遮盖的区域
    const uint16_t m_deep = Blend565(COL_MEADOW_DEEP, COL_STONE_DARK, flash * 0.18f);
    const uint16_t m_mid = Blend565(COL_MEADOW_MID, COL_MEADOW_LIGHT, flash * 0.26f);
    const uint16_t heather_bed = Blend565(COL_HEATHER_DEEP, COL_HEATHER_MID, 0.30f + flash * 0.24f);

    uint16_t meadow_grad[80];
    for (int dy = 0; dy < 80; ++dy)
    {
        const float ny = (float)dy * (1.0f / 76.0f);
        meadow_grad[dy] = Blend565(m_deep, m_mid, SmoothStep(0.0f, 0.78f, ny));
    }

    // 预计算每 4px 列的起止行与花毯带中心（仅 107 列，耗时极微）
    constexpr int MAX_BLOCKS = (MAX_ROW_W + 3) / 4;
    const int num_blocks = (w + 3) >> 2;
    uint8_t col_top[MAX_BLOCKS];
    uint8_t col_bot[MAX_BLOCKS];
    int16_t col_d1[MAX_BLOCKS];
    int16_t col_d2[MAX_BLOCKS];
    uint8_t col_rich[MAX_BLOCKS];
    int min_top = h;
    int max_bot = 0;
    const float inv_w = 1.0f / (float)w;

    for (int bx = 0; bx < num_blocks; ++bx)
    {
        const int x = bx << 2;
        const int ty = ClampI(ironFenceTopY(x, px) + 7, 0, h);
        // 仅绘制到露台石基座底缘 +1（其下全部会被不透明石砖露台完整覆盖，无需浪费 CPU）
        const int by = ClampI(fastRailY(x) + 25, ty, h);
        col_top[bx] = (uint8_t)ty;
        col_bot[bx] = (uint8_t)by;
        if (ty < min_top)
            min_top = ty;
        if (by > max_bot)
            max_bot = by;

        const float u = ClampF((float)(x - shift_meadow) * inv_w, 0.0f, 1.0f);
        col_d1[bx] = (int16_t)FastRound(96.0f - 30.0f * u + FastSinRad(u * 8.5f) * 5.0f);
        col_d2[bx] = (int16_t)FastRound(74.0f - 20.0f * u + FastSinRad(u * 11.0f + 1.1f) * 4.0f);
        col_rich[bx] = (uint8_t)FastRound((1.0f - 0.52f * u) * 255.0f);
    }

    // (1 - d/13)^2 * 256 查找表（d = 0..10，对应 bed > 0.16）
    static constexpr uint16_t BED_SQ_Q8[11] = {256, 218, 183, 152, 123, 97, 74, 54, 38, 24, 14};
    const uint32_t bed_peak = (uint32_t)FastRound(74.0f + flash * 38.0f);

    uint16_t row_buf[MAX_ROW_W];
    for (int y = min_top; y < max_bot; ++y)
    {
        int span_start = -1;
        for (int bx = 0; bx < num_blocks; ++bx)
        {
            const bool vis = (y >= col_top[bx]) && (y < col_bot[bx]);
            if (!vis)
            {
                if (span_start >= 0)
                {
                    const int x0 = span_start << 2;
                    int x1 = bx << 2;
                    if (x1 > w)
                        x1 = w;
                    HAL_Sprite_PushImage(x0, y, x1 - x0, 1, row_buf + x0);
                    span_start = -1;
                }
                continue;
            }

            if (span_start < 0)
                span_start = bx;

            int dy_rel = y - col_top[bx];
            if (dy_rel > 79)
                dy_rel = 79;
            uint16_t c = meadow_grad[dy_rel];

            const int d1 = abs(y - col_d1[bx]);
            const int d2 = abs(y - col_d2[bx]);
            const int d = (d1 < d2) ? d1 : d2;
            if (d <= 10)
            {
                const uint32_t grain_q8 = ((Hash2D(bx, y) & 3U) == 0) ? 320U : 218U;
                uint32_t a = (((uint32_t)BED_SQ_Q8[d] * col_rich[bx]) >> 8);
                a = (a * grain_q8) >> 8;
                a = (a * bed_peak) >> 8;
                if (a > 132U)
                    a = 132U;
                if (a >= 8U)
                    c = Blend565U8(c, heather_bed, (uint8_t)a);
            }
            else if ((Hash2D(bx, y >> 1) & 3U) == 0)
            {
                c = m_deep;
            }

            const int x = bx << 2;
            row_buf[x] = c;
            if (x + 1 < w)
                row_buf[x + 1] = c;
            if (x + 2 < w)
                row_buf[x + 2] = c;
            if (x + 3 < w)
                row_buf[x + 3] = c;
        }
        if (span_start >= 0)
        {
            const int x0 = span_start << 2;
            HAL_Sprite_PushImage(x0, y, w - x0, 1, row_buf + x0);
        }
    }

    // 2. 低洼花田中的细草叶（使用整型正弦表 + 遮挡剔除）
    const float grass_lean = wind_x_ * 2.2f;
    const float grass_amp = 0.6f + storm_ * 0.8f;
    const int grass_t_idx = FastRound(time_seconds_ * 3.4f * RAD_TO_LUT);
    const uint16_t g_dark = COL_GRASS_DARK;
    const uint16_t g_olive = Blend565(COL_GRASS_OLIVE, COL_STONE_LIGHT, flash * 0.22f);
    for (int i = 0; i < GRASS_COUNT; ++i)
    {
        const GrassTuft &g = grasses_[i];
        const int gx = g.x + shift_meadow;
        if (gx < -4 || gx >= w + 4)
            continue;
        if (g.y - g.h > fastRailY(gx) + 25)
            continue;
        const int idx = (grass_t_idx + ((g.x * 626) >> 8)) & 255; // 0.06 * 40.7437 * 256 ≈ 626
        const float sway = grass_lean + ((float)g_sin_lut[idx] * (1.0f / 32767.0f)) * grass_amp;
        HAL_Draw_Line(gx, g.y, gx + FastRound(sway), g.y - g.h, g.tone ? g_olive : g_dark);
    }

    // 3. 640 簇俯视低洼花田中的星点闪烁紫红石楠花（4×16 预建色表 + 整型 s^5 星芒 + 露台下剔除）
    uint16_t flower_ramp[4][16];
    uint16_t hue_dark[4];
    uint16_t hue_mid[4];
    uint16_t hue_peak[4];
    for (int hue = 0; hue < 4; ++hue)
    {
        const uint16_t dc = (hue == 2) ? COL_HEATHER_MID : COL_HEATHER_DEEP;
        const uint16_t mc = (hue == 1) ? COL_HEATHER_BRIGHT : COL_HEATHER_MID;
        const uint16_t pc = (hue == 3) ? COL_HEATHER_STAR : COL_HEATHER_SPARK;
        hue_dark[hue] = dc;
        hue_mid[hue] = mc;
        hue_peak[hue] = pc;
        for (int k = 0; k < 16; ++k)
        {
            const float lum = (float)k * (1.0f / 15.0f);
            flower_ramp[hue][k] = (lum < 0.52f)
                                      ? Blend565(dc, mc, lum * (1.0f / 0.52f))
                                      : Blend565(mc, COL_HEATHER_BRIGHT, (lum - 0.52f) * (1.0f / 0.48f));
        }
    }
    const uint16_t halo_col = Blend565U8(COL_HEATHER_DEEP, COL_HEATHER_BRIGHT, 153);

    const float wave_speed = 2.8f + fabsf(wind_x_) * 3.4f;
    const float wave_dir = (wind_x_ <= 0.0f) ? 1.0f : -1.0f;
    const int wave_t_idx = FastRound(time_seconds_ * wave_speed * wave_dir * RAD_TO_LUT);
    const int shift_d[3] = {FastRound(px * 0.60f), FastRound(px * 0.70f), FastRound(px * 0.80f)};
    const int wind_base_fp = FastRound(wind_x_ * 1.05f * 256.0f);
    const int wave_amp_fp = FastRound((0.55f + storm_ * 1.1f) * 256.0f);
    constexpr int DEPTH_BEND_Q8[3] = {90, 172, 253}; // 0.35, 0.67, 0.99 * 256
    const int flash_lum = FastRound(flash * 115.0f);
    const int flash_sp = FastRound(flash * 166.0f);
    const bool high_flash = (flash > 0.42f);

    int speed_t_idx[7] = {};
    for (int sp = 2; sp <= 6; ++sp)
        speed_t_idx[sp] = FastRound(time_seconds_ * (float)sp * 0.92f * RAD_TO_LUT);

    for (int i = 0; i < FLOWER_COUNT; ++i)
    {
        const HeatherFlower &fl = flowers_[i];
        const int base_x = fl.x - shift_d[fl.depth];
        if (base_x < -4 || base_x >= w + 4)
            continue;

        const int y = fl.y;
        const int rail_y = fastRailY(base_x);
        // 已被不透明露台石砖完全覆盖的花簇直接跳过，节省约 15~20% 计算量
        if (y > rail_y + 25)
            continue;

        const int w_idx = (((fl.x * 375) >> 8) + wave_t_idx) & 255; // 0.036 * 40.7437 * 256 ≈ 375
        const int wave_s = g_sin_lut[w_idx];                        // -32767..+32767
        const int wind_wave8 = 128 + (wave_s >> 8);                 // 0..255
        const int bend_fp = (wind_base_fp + ((wave_s * wave_amp_fp) >> 16)) * DEPTH_BEND_Q8[fl.depth];
        const int x = base_x + ((bend_fp + (bend_fp >= 0 ? 32768 : -32768)) >> 16);

        // 贴近露台外墙正下方的阴影衰减（rail_y - 16 .. rail_y + 10）
        int under_wall_shade8 = 0;
        const int wy = y - (rail_y - 16);
        if (wy > 0)
            under_wall_shade8 = (wy >= 26) ? 255 : (wy * 255) / 26;

        const int s_idx = (speed_t_idx[fl.speed] + fl.phase) & 255;
        const int s8 = 128 + (g_sin_lut[s_idx] >> 8);
        const int s2 = (s8 * s8) >> 8;
        const int sparkle8 = (((s2 * s2) >> 8) * s8) >> 8; // 精确整型 s^5 (0..255)

        int lum8 = 71 + ((wind_wave8 * 71) >> 8) + ((sparkle8 * 184) >> 8) + flash_lum;
        lum8 = (lum8 * (255 - ((under_wall_shade8 * 92) >> 8))) >> 8;
        if (lum8 > 255)
            lum8 = 255;

        const uint8_t hue = fl.hue;
        uint16_t main_col = flower_ramp[hue][lum8 >> 4];
        if (sparkle8 > 158 || high_flash)
        {
            int sp_t = (sparkle8 > 158 ? ((sparkle8 - 158) * 717) >> 8 : 0) + flash_sp;
            if (sp_t > 255)
                sp_t = 255;
            sp_t = (sp_t * (255 - ((under_wall_shade8 * 77) >> 8))) >> 8;
            main_col = Blend565U8(main_col, hue_peak[hue], (uint8_t)sp_t);
        }

        if (fl.size == 1)
        {
            HAL_Draw_Pixel(x, y, main_col);
            if (sparkle8 > 214 && fl.depth >= 1)
            {
                HAL_Draw_Pixel(x, y - 1, halo_col);
                if (sparkle8 > 235)
                {
                    HAL_Draw_Pixel(x - 1, y, halo_col);
                    HAL_Draw_Pixel(x + 1, y, halo_col);
                }
            }
        }
        else if (fl.size == 2)
        {
            HAL_Draw_Pixel(x - 1, y + 1, hue_dark[hue]);
            HAL_Draw_Pixel(x, y, main_col);
            if (sparkle8 > 184)
                HAL_Draw_Pixel(x + 1, y, Blend565U8(main_col, COL_HEATHER_STAR, 173));
        }
        else
        {
            HAL_Draw_Pixel(x - 1, y + 1, hue_dark[hue]);
            HAL_Draw_Pixel(x + 1, y + 1, hue_mid[hue]);
            HAL_Draw_Pixel(x, y, main_col);
            int top_t = (sparkle8 * 282) >> 8;
            if (top_t > 255)
                top_t = 255;
            HAL_Draw_Pixel(x, y - 1, Blend565U8(hue_mid[hue], hue_peak[hue], (uint8_t)top_t));
        }
    }

    // 4. 少量深色细草尖穿插覆盖
    const int grass_dx = FastRound(grass_lean * 0.9f);
    for (int i = 0; i < GRASS_COUNT; i += 3)
    {
        const GrassTuft &g = grasses_[i];
        const int gx = g.x + shift_meadow;
        if (gx < 0 || gx >= w)
            continue;
        if (g.y - (g.h >> 1) > fastRailY(gx) + 25)
            continue;
        HAL_Draw_Line(gx, g.y + 1, gx + grass_dx, g.y - (g.h >> 1), COL_MEADOW_DEEP);
    }

    // 5. 高位露台外悬墙体向下方花田投射的深沉阴影带（按等高 rail_y 合并为宽条，减少 Blend 调用次数）
    int x = 0;
    while (x < w)
    {
        const int ry = fastRailY(x);
        int x1 = x + 1;
        while (x1 < w && fastRailY(x1) == ry)
            ++x1;
        const int rw = x1 - x;
        HAL_Blend_Rect(x, ry - 10, rw, 5, COL_DROP_SHADOW, 48);
        HAL_Blend_Rect(x, ry - 5, rw, 6, COL_DROP_SHADOW, 108);
        HAL_Blend_Rect(x, ry + 1, rw, 18, COL_DROP_SHADOW, 96);
        x = x1;
    }
}

void UIWutheringHeights::drawTerraceAndBalustrade(float flash, float px) const
{
    const int w = width_ > MAX_ROW_W ? MAX_ROW_W : width_;
    const int h = height_;

    const uint16_t st_shadow = COL_STONE_SHADOW;
    const uint16_t st_dark = Blend565(COL_STONE_DARK, COL_STONE_MID, flash * 0.22f);
    const uint16_t st_mid = Blend565(COL_STONE_MID, COL_STONE_LIGHT, flash * 0.30f);
    const uint16_t st_light = Blend565(COL_STONE_LIGHT, COL_STONE_WET_RIM, flash * 0.42f);
    const uint16_t st_rim = Blend565(COL_STONE_WET_RIM, COL_LIGHTNING_BOLT, flash * 0.55f);

    const uint16_t tile_dark = COL_TILE_DARK;
    const uint16_t tile_mid = Blend565(COL_TILE_MID, COL_STONE_MID, flash * 0.26f);
    const uint16_t tile_grout = Blend565(COL_TILE_GROUT, COL_STONE_LIGHT, flash * 0.34f);

    // 预建地砖湿润反光与基座接缝暗影变体（内层循环零 Blend565）
    const uint16_t wet_tint = (flash > 0.25f) ? st_rim : COL_HEATHER_DEEP;
    const uint16_t tile_dark_wet = Blend565U8(tile_dark, wet_tint, 82);
    const uint16_t tile_mid_wet = Blend565U8(tile_mid, wet_tint, 82);
    const uint16_t tile_dark_sh = Blend565U8(tile_dark, st_shadow, 140);
    const uint16_t tile_mid_sh = Blend565U8(tile_mid, st_shadow, 140);
    const uint16_t tile_dark_wet_sh = Blend565U8(tile_dark_wet, st_shadow, 140);
    const uint16_t tile_mid_wet_sh = Blend565U8(tile_mid_wet, st_shadow, 140);

    constexpr int RAIL_TOP_W = 5;
    constexpr int BALUSTER_H = 14;
    constexpr int CURB_H = 5;
    constexpr int RAIL_TOTAL_H = RAIL_TOP_W + BALUSTER_H + CURB_H; // 24
    const int p_shift = FastRound(px * 0.96f);
    const int rail_b_fp = FastRound((123.0f - px * 0.96f * 0.140f) * 256.0f);

    // 预计算每列栏杆顶 Y 与石基座底 Y
    int16_t rail_y_col[MAX_ROW_W];
    int16_t curb_bot_col[MAX_ROW_W];
    for (int x = 0; x < w; ++x)
    {
        const int ry = (rail_b_fp - x * 36 + 128) >> 8;
        rail_y_col[x] = (int16_t)ry;
        curb_bot_col[x] = (int16_t)(ry + RAIL_TOTAL_H);
    }

    // 1. 高位露台湿润菱格石砖平面：改为行主序定点投影 + 每行一次 HAL_Sprite_PushImage
    const int min_tile_y = ClampI(curb_bot_col[w - 1], 0, h);
    uint16_t row_buf[MAX_ROW_W];
    int x_start = w - 1;
    for (int y = min_tile_y; y < h; ++y)
    {
        while (x_start > 0 && curb_bot_col[x_start - 1] <= y)
            --x_start;
        if (curb_bot_col[x_start] > y)
            continue;

        const float depth = 1.0f + (float)(h - y) * 0.022f;
        const int32_t sx_step = FastRound(depth * 0.85f * 256.0f);
        const int32_t sy_step = FastRound((1.85f + depth * 0.35f) * 256.0f);
        int32_t sx_fp = (x_start + p_shift - 214) * sx_step;

        for (int x = x_start; x < w; ++x, sx_fp += sx_step)
        {
            const int dy_curb = y - curb_bot_col[x];
            const int32_t sy_fp = dy_curb * sy_step;
            const int u = (sx_fp + sy_fp + 128) >> 8;
            const int v = (sx_fp - sy_fp + 128) >> 8;

            if (((u & 15) == 0) || ((v & 15) == 0))
            {
                row_buf[x] = tile_grout;
            }
            else
            {
                const bool alt = (((u >> 4) + (v >> 4)) & 1) != 0;
                const bool wet = (dy_curb < 24) && ((Hash2D(x + p_shift, y) & 31U) == 0);
                const bool sh = (dy_curb < 3);
                uint16_t tc;
                if (!sh)
                    tc = wet ? (alt ? tile_mid_wet : tile_dark_wet) : (alt ? tile_mid : tile_dark);
                else
                    tc = wet ? (alt ? tile_mid_wet_sh : tile_dark_wet_sh) : (alt ? tile_mid_sh : tile_dark_sh);
                row_buf[x] = tc;
            }
        }
        HAL_Sprite_PushImage(x_start, y, w - x_start, 1, row_buf + x_start);
    }

    // 落在高位露台湿润石砖上的零星紫红残瓣
    constexpr int FALLEN_X[7] = {152, 188, 224, 326, 358, 386, 408};
    constexpr int FALLEN_DY[7] = {6, 14, 19, 10, 22, 14, 28};
    for (int i = 0; i < 7; ++i)
    {
        const int fx = FALLEN_X[i] - p_shift;
        if (fx >= 2 && fx < w - 2)
        {
            const int fy = curb_bot_col[fx] + FALLEN_DY[i];
            if (fy >= 0 && fy < h - 1)
            {
                HAL_Draw_Pixel(fx, fy, COL_HEATHER_BRIGHT);
                HAL_Draw_Pixel(fx + 1, fy, COL_HEATHER_DEEP);
            }
        }
    }

    // 2. 透视石质葫芦栏柱（每行 1 次微跨度 HAL_Sprite_PushImage）
    static constexpr uint8_t BALUSTER_HW[BALUSTER_H] = {3, 3, 1, 1, 1, 2, 2, 3, 3, 3, 3, 2, 2, 3};
    uint16_t bal_span[9];
    for (int bx = -12; bx <= w + 12; bx += 12)
    {
        const int x = bx - (p_shift % 12);
        const int top_y = ((rail_b_fp - x * 36 + 128) >> 8) + RAIL_TOP_W;
        if (top_y >= h)
            continue;

        for (int dy = 0; dy < BALUSTER_H; ++dy)
        {
            const int y = top_y + dy;
            if (y < 0 || y >= h)
                continue;
            const int hw = BALUSTER_HW[dy];
            const int span_w = hw * 2 + 1;
            bal_span[0] = st_light;
            if (hw >= 2)
            {
                bal_span[1] = st_mid;
                for (int k = 2; k < span_w - 1; ++k)
                    bal_span[k] = st_dark;
            }
            else
            {
                bal_span[1] = st_dark;
            }
            bal_span[span_w - 1] = st_shadow;
            HAL_Sprite_PushImage(x - hw, y, span_w, 1, bal_span);
        }
    }

    // 3. 俯视可见厚度的石扶手顶面 + 垂面 + 底部石基座（按等高水平段批量块推送，4280 次像素调用→约 120 次块推）
    const int splash_t = (int)(time_seconds_ * 18.0f);
    const uint32_t splash_thresh = (uint32_t)(3 + (int)(storm_ * 6.0f));
    uint16_t rail_blk[5 * 16];
    uint16_t curb_blk[5 * 16];

    int rx = 0;
    while (rx < w)
    {
        const int top_y = rail_y_col[rx];
        int rx1 = rx + 1;
        while (rx1 < w && rail_y_col[rx1] == top_y && (rx1 - rx) < 16)
            ++rx1;
        const int rw = rx1 - rx;

        for (int dx = 0; dx < rw; ++dx)
        {
            const int x = rx + dx;
            const int grain = (int)(Hash2D(x + p_shift, top_y) & 3U);
            rail_blk[0 * rw + dx] = (grain == 0) ? st_rim : st_light;
            rail_blk[1 * rw + dx] = (grain == 1) ? st_light : st_mid;
            rail_blk[2 * rw + dx] = (grain == 2) ? st_mid : st_light;
            rail_blk[3 * rw + dx] = st_dark;
            rail_blk[4 * rw + dx] = st_shadow;

            curb_blk[0 * rw + dx] = st_light;
            curb_blk[1 * rw + dx] = st_mid;
            curb_blk[2 * rw + dx] = st_dark;
            curb_blk[3 * rw + dx] = st_dark;
            curb_blk[4 * rw + dx] = st_shadow;

            if ((Hash2D(x, splash_t) & 255U) < splash_thresh)
                HAL_Draw_Pixel(x, top_y - 1, st_rim);
        }
        HAL_Sprite_PushImage(rx, top_y, rw, 5, rail_blk);
        HAL_Sprite_PushImage(rx, top_y + RAIL_TOP_W + BALUSTER_H, rw, 5, curb_blk);
        rx = rx1;
    }

    // 4. 栏杆上的两枚雕刻圆石球柱头
    constexpr int ORB_WORLD_X[2] = {196, 354};
    static constexpr uint8_t ORB_HW[9] = {0, 3, 3, 4, 4, 4, 3, 3, 0};
    uint16_t orb_span[9];
    for (int i = 0; i < 2; ++i)
    {
        const int ox = ORB_WORLD_X[i] - p_shift;
        const int rail_y = (rail_b_fp - ox * 36 + 128) >> 8;
        HAL_Fill_Rect(ox - 5, rail_y - 1, 11, 22, st_dark);
        HAL_Draw_Line(ox - 5, rail_y - 1, ox - 5, rail_y + 20, st_light);
        HAL_Draw_Line(ox - 4, rail_y - 1, ox - 4, rail_y + 20, st_mid);
        HAL_Draw_Line(ox + 5, rail_y - 1, ox + 5, rail_y + 20, st_shadow);

        const int cy = rail_y - 5;
        for (int dy = -4; dy <= 4; ++dy)
        {
            const int hw = ORB_HW[dy + 4];
            for (int dx = -hw; dx <= hw; ++dx)
            {
                const int shade8 = ClampI(158 - dx * 36 - dy * 36, 0, 255);
                orb_span[dx + hw] = (shade8 > 199) ? st_rim : Blend565U8(st_shadow, st_light, (uint8_t)shade8);
            }
            HAL_Sprite_PushImage(ox - hw, cy + dy, hw * 2 + 1, 1, orb_span);
        }
    }
}

void UIWutheringHeights::drawGothicTower(float flash, float px) const
{
    const int base_x = 276 - FastRound(px * 0.96f);
    const int left_x = base_x - 28;
    const int corner_x = base_x + 4;
    const int right_x = base_x + 28;
    const int top_ledge_y = 54;
    const int bot_y = height_;

    const float bough_flicker = 0.78f + 0.14f * FastSinRad(time_seconds_ * 2.4f) +
                                0.08f * FastSinRad(time_seconds_ * 11.3f) * FastCosRad(time_seconds_ * 7.1f);
    const float gold_cast = ClampF(bough_flicker * 0.55f + flash * 0.25f, 0.0f, 1.0f);

    const uint16_t st_shadow = COL_STONE_SHADOW;
    const uint16_t st_dark = Blend565(COL_STONE_DARK, COL_STONE_MID, flash * 0.24f);
    const uint16_t st_mid = Blend565(COL_STONE_MID, COL_STONE_LIGHT, flash * 0.34f);
    const uint16_t st_light = Blend565(COL_STONE_LIGHT, COL_STONE_WET_RIM, flash * 0.44f);
    const uint16_t st_rim = Blend565(COL_STONE_WET_RIM, COL_LIGHTNING_BOLT, flash * 0.52f);
    const uint16_t st_gold_rim = Blend565(st_light, COL_BOUGH_GOLD, gold_cast * 0.68f);
    const uint16_t st_right_rim = Blend565(st_light, COL_BOUGH_AMBER, gold_cast * 0.45f);

    // 1. 塔身两点俯视双立面
    HAL_Fill_Rect(left_x, top_ledge_y, corner_x - left_x, bot_y - top_ledge_y, st_dark);
    HAL_Fill_Rect(corner_x, top_ledge_y, right_x - corner_x, bot_y - top_ledge_y, st_shadow);

    HAL_Draw_Line(left_x, top_ledge_y, left_x, bot_y, st_light);
    HAL_Draw_Line(left_x + 1, top_ledge_y, left_x + 1, bot_y, st_mid);
    HAL_Draw_Line(corner_x - 1, top_ledge_y, corner_x - 1, bot_y, st_light);
    HAL_Draw_Line(corner_x, top_ledge_y, corner_x, bot_y, st_shadow);

    // 2. 左前立面哥特尖拱与交错砖缝肌理（每行预混 3 阶砖色 + 单次 HAL_Sprite_PushImage）
    const int arch_l = left_x + 5;
    const int arch_r = corner_x - 5;
    const int arch_cx = (arch_l + arch_r) / 2;
    const int arch_hw = (arch_r - arch_l) / 2;
    const int arch_top = top_ledge_y + 10;
    const int arch_spring = arch_top + 12;
    const int gold_warm_peak = FastRound(gold_cast * 56.0f); // 0.22 * 255 ≈ 56

    uint16_t arch_span[48];
    for (int y = arch_top; y < bot_y - 3; ++y)
    {
        int hw = arch_hw;
        if (y < arch_spring)
        {
            const int u_q8 = ((y - arch_top) << 8) / (arch_spring - arch_top);
            // (sqrt(u)*3 + u)/4 贴合 u^0.72 的哥特尖拱曲线，零 powf 调用
            const int curve_q8 = (g_sqrt_lut[ClampI(u_q8, 0, 256)] * 3 + u_q8) >> 2;
            hw = (arch_hw * curve_q8 + 128) >> 8;
        }
        if (hw <= 1)
            continue;

        const int x0 = arch_cx - hw;
        const int x1 = arch_cx + hw;
        const int brick_row = (y - arch_top) / 3;
        const bool mortar_y = ((y - arch_top) % 3) == 0;
        const int row_off = (brick_row & 1) * 3;

        uint16_t bc_l = st_light;
        uint16_t bc_m = st_mid;
        uint16_t bc_d = st_dark;
        if (y < arch_top + 7)
        {
            bc_l = Blend565U8(bc_l, st_shadow, 107);
            bc_m = Blend565U8(bc_m, st_shadow, 107);
            bc_d = Blend565U8(bc_d, st_shadow, 107);
        }
        const int dy_top = y - arch_top;
        if (dy_top < 22 && gold_warm_peak > 4)
        {
            const uint8_t tw = (uint8_t)((gold_warm_peak * (22 - dy_top)) / 22);
            bc_l = Blend565U8(bc_l, COL_BOUGH_AMBER, tw);
            bc_m = Blend565U8(bc_m, COL_BOUGH_AMBER, tw);
            bc_d = Blend565U8(bc_d, COL_BOUGH_AMBER, tw);
        }

        arch_span[0] = st_shadow;
        int idx = 1;
        if (mortar_y)
        {
            for (int x = x0; x <= x1; ++x)
                arch_span[idx++] = st_shadow;
        }
        else
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int dx = x - x0;
                if (((dx + row_off) % 6) == 0)
                {
                    arch_span[idx++] = st_shadow;
                }
                else
                {
                    const uint32_t bh = Hash2D(dx / 6, brick_row);
                    arch_span[idx++] = ((bh & 3U) == 0) ? bc_l : (((bh & 1U) == 0) ? bc_m : bc_d);
                }
            }
        }
        arch_span[idx++] = (y < arch_spring) ? st_gold_rim : st_light;
        HAL_Sprite_PushImage(x0 - 1, y, idx, 1, arch_span);
    }

    // 右侧面深影暗拱
    const int r_arch_l = corner_x + 5;
    const int r_arch_r = right_x - 5;
    HAL_Draw_Line(r_arch_l, top_ledge_y + 18, r_arch_l, bot_y - 5, st_dark);
    HAL_Draw_Line(r_arch_r, top_ledge_y + 18, r_arch_r, bot_y - 5, st_dark);
    HAL_Draw_Line(r_arch_l, top_ledge_y + 18, (r_arch_l + r_arch_r) / 2, top_ledge_y + 9, st_mid);
    HAL_Draw_Line(r_arch_r, top_ledge_y + 18, (r_arch_l + r_arch_r) / 2, top_ledge_y + 9, st_dark);

    // 3. 两点俯视透视哥特雕花挑檐（按等高水平段批量推送 6px 高石檐块）
    auto corniceY = [corner_x, top_ledge_y](int x) -> int
    {
        const int dist = abs(x - corner_x);
        return top_ledge_y - 5 + ((x < corner_x) ? -(dist / 9) : -(dist / 11));
    };
    uint16_t cornice_blk[6 * 16];
    int cx = left_x - 4;
    const int cx_end = right_x + 3;
    while (cx <= cx_end)
    {
        const int ly = corniceY(cx);
        int cx1 = cx + 1;
        while (cx1 <= cx_end && corniceY(cx1) == ly && (cx1 - cx) < 16)
            ++cx1;
        const int rw = cx1 - cx;
        for (int dx = 0; dx < rw; ++dx)
        {
            const bool on_left = (cx + dx <= corner_x + 1);
            cornice_blk[0 * rw + dx] = on_left ? st_gold_rim : st_right_rim;
            cornice_blk[1 * rw + dx] = on_left ? st_mid : st_dark;
            cornice_blk[2 * rw + dx] = on_left ? st_mid : st_dark;
            cornice_blk[3 * rw + dx] = st_dark;
            cornice_blk[4 * rw + dx] = st_shadow;
            cornice_blk[5 * rw + dx] = st_shadow;
        }
        HAL_Sprite_PushImage(cx, ly, rw, 6, cornice_blk);
        cx = cx1;
    }

    // 4. 塔顶双阶梯哥特小尖塔（每行 1 次 HAL_Sprite_PushImage）
    const int spire_l = left_x - 1;
    const int spire_r = right_x - 2;
    uint16_t spire_span[16];
    for (int s = 0; s < 2; ++s)
    {
        const int sx = (s == 0) ? spire_l : spire_r;
        const int top_y = (s == 0) ? 35 : 37;
        const int base_sy = top_ledge_y - 5;
        const int span_h = base_sy - top_y + 1;
        const uint16_t body_c = (s == 0) ? st_dark : st_shadow;
        const uint16_t l_rim = (s == 0) ? st_rim : st_gold_rim;
        const uint16_t r_rim = (s == 0) ? st_gold_rim : st_light;

        for (int y = top_y; y <= base_sy; ++y)
        {
            const int step_hw = 1 + ((y - top_y) * 42) / (span_h * 10);
            const int sw = step_hw * 2 + 1;
            const uint16_t fill_c = ((y % 3) == 0) ? st_mid : body_c;
            spire_span[0] = l_rim;
            for (int k = 1; k < sw - 1; ++k)
                spire_span[k] = fill_c;
            spire_span[sw - 1] = r_rim;
            HAL_Sprite_PushImage(sx - step_hw, y, sw, 1, spire_span);
        }
    }

    // 中间破损石垛（托住金枝根部）
    HAL_Fill_Triangle(left_x + 7, top_ledge_y - 5, left_x + 14, top_ledge_y - 12, left_x + 21, top_ledge_y - 5, st_dark);
    HAL_Draw_Line(left_x + 14, top_ledge_y - 12, left_x + 21, top_ledge_y - 5, st_gold_rim);
    HAL_Fill_Triangle(corner_x - 2, top_ledge_y - 5, corner_x + 6, top_ledge_y - 14, corner_x + 14, top_ledge_y - 5, st_shadow);
    HAL_Draw_Line(corner_x - 2, top_ledge_y - 5, corner_x + 6, top_ledge_y - 14, st_gold_rim);
}

void UIWutheringHeights::drawGoldenBough(float flash, float px) const
{
    const int bx = 274 - FastRound(px * 0.96f);
    const int base_y = 47;

    const float breath = 0.5f + 0.5f * FastSinRad(time_seconds_ * 2.5f);
    const float shimmer = 0.5f + 0.5f * FastSinRad(time_seconds_ * 11.7f + FastCosRad(time_seconds_ * 6.3f));
    const float spark_peak = shimmer * shimmer * shimmer;
    const float power = ClampF(0.68f + breath * 0.22f + spark_peak * 0.24f + flash * 0.35f, 0.0f, 1.25f);

    const int glow_rx = FastRound(LerpF(24.0f, 34.0f, ClampF(power - 0.3f, 0.0f, 1.0f)));
    const int glow_ry = FastRound(LerpF(19.0f, 27.0f, ClampF(power - 0.3f, 0.0f, 1.0f)));
    DrawSoftGlowOval(bx, base_y - 18, glow_rx, glow_ry, COL_BOUGH_AMBER, (uint8_t)FastRound(power * 72.0f));
    DrawSoftGlowOval(bx, base_y - 19, glow_rx / 2, glow_ry / 2, COL_BOUGH_GOLD, (uint8_t)FastRound(power * 92.0f));
    DrawSoftGlowOval(bx, base_y - 21, 7, 10, COL_BOUGH_CORE, (uint8_t)FastRound(power * 105.0f));

    const uint16_t c_outer = Blend565(COL_BOUGH_AMBER, COL_BOUGH_GOLD, 0.35f + spark_peak * 0.35f);
    const uint16_t c_mid = Blend565(COL_BOUGH_GOLD, COL_BOUGH_CORE, 0.40f + breath * 0.35f);
    const uint16_t c_core = Blend565(COL_BOUGH_CORE, COL_BOUGH_WHITE, ClampF(spark_peak + flash * 0.5f, 0.0f, 1.0f));

    const int p0x = bx, p0y = base_y;
    const int p1x = bx - 1, p1y = base_y - 11;
    const int p2x = bx + 1, p2y = base_y - 23;
    const int p3x = bx - 1, p3y = base_y - 34;

    auto drawTwig = [&](int x0, int y0, int x1, int y1, bool thick)
    {
        if (thick)
        {
            HAL_Draw_Line(x0 - 1, y0, x1 - 1, y1, c_outer);
            HAL_Draw_Line(x0 + 1, y0, x1 + 1, y1, c_outer);
            HAL_Draw_Line(x0, y0, x1, y1, c_core);
        }
        else
        {
            HAL_Draw_Line(x0, y0 + 1, x1, y1 + 1, c_outer);
            HAL_Draw_Line(x0, y0, x1, y1, c_mid);
        }
    };

    drawTwig(p0x, p0y, p1x, p1y, true);
    drawTwig(p1x, p1y, p2x, p2y, true);
    drawTwig(p2x, p2y, p3x, p3y, false);
    HAL_Draw_Line(p2x, p2y, p3x, p3y, c_core);

    drawTwig(p1x, p1y - 1, bx - 9, base_y - 19, false);
    drawTwig(bx - 9, base_y - 19, bx - 14, base_y - 26, false);
    drawTwig(bx - 9, base_y - 19, bx - 7, base_y - 28, false);
    drawTwig(p2x, p2y, bx - 8, base_y - 31, false);

    drawTwig(p1x, p1y - 4, bx + 9, base_y - 21, false);
    drawTwig(bx + 9, base_y - 21, bx + 15, base_y - 29, false);
    drawTwig(bx + 9, base_y - 21, bx + 12, base_y - 17, false);
    drawTwig(p2x, p2y - 2, bx + 8, base_y - 33, false);

    const int bud_x[6] = {p3x, bx - 14, bx - 7, bx + 15, bx + 8, bx - 8};
    const int bud_y[6] = {p3y, base_y - 26, base_y - 28, base_y - 29, base_y - 33, base_y - 31};
    for (int i = 0; i < 6; ++i)
    {
        const float bs = 0.5f + 0.5f * FastSinRad(time_seconds_ * (5.2f + (float)i * 1.1f) + (float)i * 1.9f);
        const float b_spark = bs * bs * bs;
        const uint16_t bc = Blend565(COL_BOUGH_GOLD, COL_BOUGH_WHITE, ClampF(b_spark + flash * 0.4f, 0.0f, 1.0f));
        HAL_Draw_Pixel(bud_x[i], bud_y[i], bc);
        if (b_spark > 0.72f)
        {
            HAL_Draw_Pixel(bud_x[i] - 1, bud_y[i], COL_BOUGH_GOLD);
            HAL_Draw_Pixel(bud_x[i] + 1, bud_y[i], COL_BOUGH_GOLD);
            HAL_Draw_Pixel(bud_x[i], bud_y[i] - 1, COL_BOUGH_CORE);
        }
    }

    const float px_shift = px * 0.96f;
    for (int i = 0; i < BOUGH_MOTE_COUNT; ++i)
    {
        const BoughMote &m = bough_motes_[i];
        const float life_f = ClampF(m.life / m.max_life, 0.0f, 1.0f);
        const int mx = FastRound(m.x - px_shift);
        const int my = FastRound(m.y);
        if (mx < 0 || mx >= width_ || my < 0 || my >= height_)
            continue;
        const float tw = 0.5f + 0.5f * FastSinRad(time_seconds_ * 8.0f + m.phase);
        HAL_Draw_Pixel(mx, my, Blend565(COL_BOUGH_AMBER, COL_BOUGH_WHITE, life_f * tw));
    }
}

void UIWutheringHeights::drawPetals(uint8_t min_depth, uint8_t max_depth, float flash, float px) const
{
    const uint16_t edge_dark = Blend565U8(COL_HEATHER_DEEP, COL_PETAL_DARK, 166);
    const uint16_t edge_bright = Blend565U8(COL_HEATHER_DEEP, COL_PETAL_BRIGHT, 166);
    const float flash_add = flash * 0.45f;

    for (int i = 0; i < PETAL_COUNT; ++i)
    {
        const Petal &p = petals_[i];
        if (p.depth < min_depth || p.depth > max_depth)
            continue;

        const float p_mul = (p.depth == 0) ? 0.65f : (p.depth == 1 ? 1.05f : 1.32f);
        const int x = FastRound(p.x - px * p_mul);
        const int y = FastRound(p.y);
        if (x < -3 || x >= width_ + 3 || y < -3 || y >= height_ + 3)
            continue;

        const float spin_val = FastSinRad(time_seconds_ * p.spin + p.phase);
        const float shine = 0.5f + 0.5f * spin_val;
        const uint16_t base_c = (p.hue == 0) ? COL_PETAL_DARK : COL_PETAL_BRIGHT;
        const uint16_t edge_c = (p.hue == 0) ? edge_dark : edge_bright;
        const uint16_t col = Blend565(base_c, COL_PETAL_HIGHLIGHT, ClampF(shine * 0.72f + flash_add, 0.0f, 1.0f));

        if (p.depth == 0)
        {
            HAL_Draw_Pixel(x, y, col);
            if (fabsf(spin_val) > 0.35f)
                HAL_Draw_Pixel(x + 1, y, edge_c);
        }
        else if (p.depth == 1)
        {
            HAL_Draw_Pixel(x, y, col);
            HAL_Draw_Pixel(x + 1, y, col);
            if (spin_val > 0.1f)
                HAL_Draw_Pixel(x + 1, y + 1, edge_c);
            else if (spin_val < -0.1f)
                HAL_Draw_Pixel(x, y - 1, edge_c);
        }
        else
        {
            HAL_Draw_Pixel(x - 1, y, edge_c);
            HAL_Draw_Pixel(x, y, col);
            HAL_Draw_Pixel(x + 1, y, col);
            HAL_Draw_Pixel(x, y + 1, edge_c);
            if (shine > 0.65f)
                HAL_Draw_Pixel(x + 1, y - 1, COL_PETAL_HIGHLIGHT);
        }
    }
}

void UIWutheringHeights::drawRain(uint8_t layer_mask, float flash) const
{
    const float slant_mul = wind_x_ * 0.52f;
    const float len_mul = LerpF(0.82f, 1.25f, storm_);
    const int active_count = FastRound(LerpF(24.0f, (float)RAIN_COUNT, storm_));

    uint16_t rain_cols[3] = {COL_RAIN_FAR, COL_RAIN_MID, COL_RAIN_NEAR};
    if (flash > 0.05f)
    {
        const uint8_t ft = (uint8_t)ClampI(FastRound(flash * 140.0f), 0, 255);
        for (int k = 0; k < 3; ++k)
            rain_cols[k] = Blend565U8(rain_cols[k], COL_LIGHTNING_BOLT, ft);
    }

    for (int i = 0; i < active_count; ++i)
    {
        const RainDrop &r = rains_[i];
        if (((1U << r.layer) & layer_mask) == 0)
            continue;

        const float len = (float)r.length * len_mul;
        const float dx = slant_mul * len * (r.layer == 0 ? 0.65f : 1.0f);
        const int x0 = FastRound(r.x);
        const int y0 = FastRound(r.y);
        const int x1 = FastRound(r.x + dx);
        const int y1 = FastRound(r.y + len);
        HAL_Draw_Line(x0, y0, x1, y1, rain_cols[r.layer]);
    }
}

void UIWutheringHeights::draw() const
{
    if (width_ <= 0 || height_ <= 0)
        return;

    EnsureMathLuts();
    const float flash = lightning_flash_;
    const float px = parallax_px_;

    drawStormSkyAndLightning(flash, px);
    drawIndustrialSkylineAndCrags(flash, px);
    drawRain(0x01, flash);
    drawIronFence(flash, px);
    drawMeadowAndTwinklingFlowers(flash, px);
    drawPetals(0, 0, flash, px);
    drawTerraceAndBalustrade(flash, px);
    drawGothicTower(flash, px);
    drawGoldenBough(flash, px);
    drawPetals(1, 2, flash, px);
    drawRain(0x06, flash);
}
