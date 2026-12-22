/*
【模块职责】实现 428×142 长条屏的高精细像素风“白鲸心脏”程序化场景渲染与物理状态机。
【性能优化策略】面向 ESP32-S3 240MHz 实板稳定 30 FPS：
  1. 预计算静态纹理场：在 reset() 中一次性生成地面大理石脉络图、天窗蜂窝叶脉图与远景骨肋孔隙掩码；
  2. 消除内层浮点三角函数与 lroundf：全部逐像素循环改为 256 项整型正弦查表 + 定点 RGB565 混合 + 16 阶色带 LUT；
  3. 整行/整段批量推入 Sprite：远景穹顶、骨肋廊、天窗、地面、拱柱、心囊与前景暗柱全部按行拼入栈上行缓冲，
     每行仅调用一次 HAL_Sprite_PushImage()，把每帧数万次单像素 drawPixel 虚调用压缩到数百次整行拷贝。
【资源约束】全部状态保存在 UIWhaleHeart 实例内（由 AppWhaleHeart 按需在 onCreate 创建、onDestroy 释放），
不增加常驻静态 DRAM，也不申请第二块全屏缓冲。
*/
#include "ui/ui_whale_heart.h"

#include <math.h>
#include <string.h>

#include "hal/hal.h"

namespace
{
    constexpr float PI_F = 3.14159265f;
    constexpr float MAX_ROLL_DEG = 20.0f;
    constexpr float MAX_PARALLAX_PX = 15.0f;
    constexpr float HARPOON_FLIGHT_SEC = 0.14f;
    constexpr float HARPOON_TRAIL_SEC = 0.56f;
    constexpr int MAX_LINE_W = 428;

    // 256 项整型正弦查表（-127 ~ +127），替代渲染内层循环中的 sinf/cosf。
    int8_t g_sin_lut[256];
    uint8_t g_sqrt_lut[256]; // g_sqrt_lut[i] = round(sqrt(i / 255.0) * 255)
    bool g_luts_ready = false;

    void EnsureLuts()
    {
        if (g_luts_ready)
            return;
        for (int i = 0; i < 256; ++i)
        {
            g_sin_lut[i] = (int8_t)lroundf(sinf((float)i * (2.0f * PI_F / 256.0f)) * 127.0f);
            g_sqrt_lut[i] = (uint8_t)lroundf(sqrtf((float)i / 255.0f) * 255.0f);
        }
        g_luts_ready = true;
    }

    inline int FastSin8(int idx) { return (int)g_sin_lut[idx & 255]; }
    inline int FastCos8(int idx) { return (int)g_sin_lut[(idx + 64) & 255]; }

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

    inline float LerpF(float a, float b, float t) { return a + (b - a) * t; }

    inline float SmoothStep(float edge0, float edge1, float x)
    {
        const float t = ClampF((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    constexpr uint16_t Rgb565(uint8_t r, uint8_t g, uint8_t b)
    {
        return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    }

    /** 纯整型定点 RGB565 线性混合（t: 0..255），无浮点运算与 lroundf 开销。 */
    inline uint16_t Blend565U8(uint16_t a, uint16_t b, uint8_t t)
    {
        if (t == 0)
            return a;
        if (t == 255)
            return b;
        const int ar = (a >> 11) & 0x1F;
        const int ag = (a >> 5) & 0x3F;
        const int ab = a & 0x1F;
        const int br = (b >> 11) & 0x1F;
        const int bg = (b >> 5) & 0x3F;
        const int bb = b & 0x1F;
        const int r = ar + (((br - ar) * (int)t + 128) >> 8);
        const int g = ag + (((bg - ag) * (int)t + 128) >> 8);
        const int blue = ab + (((bb - ab) * (int)t + 128) >> 8);
        return (uint16_t)((r << 11) | (g << 5) | blue);
    }

    inline uint16_t Blend565(uint16_t a, uint16_t b, float amount)
    {
        const int t = (int)(ClampF(amount, 0.0f, 1.0f) * 255.0f + 0.5f);
        return Blend565U8(a, b, (uint8_t)t);
    }

    inline uint32_t Hash2D(int x, int y)
    {
        uint32_t h = (uint32_t)(x * 374761393 + y * 668265263);
        h = (h ^ (h >> 13)) * 1274126177U;
        return h ^ (h >> 16);
    }

    /** 构造 16 阶五段平滑 RGB565 渐变表，避免在逐像素循环中重复做通道拆分。 */
    void BuildFiveToneRamp(uint16_t ramp[16],
                           uint16_t c0, uint16_t c1, uint16_t c2, uint16_t c3, uint16_t c4)
    {
        for (int i = 0; i < 16; ++i)
        {
            const float s = (float)i / 15.0f;
            if (s < 0.28f)
                ramp[i] = Blend565(c0, c1, s / 0.28f);
            else if (s < 0.62f)
                ramp[i] = Blend565(c1, c2, (s - 0.28f) / 0.34f);
            else if (s < 0.88f)
                ramp[i] = Blend565(c2, c3, (s - 0.62f) / 0.26f);
            else
                ramp[i] = Blend565(c3, c4, (s - 0.88f) / 0.12f);
        }
    }

    void BuildThreeToneRamp(uint16_t ramp[16], uint16_t c0, uint16_t c1, uint16_t c2)
    {
        for (int i = 0; i < 16; ++i)
        {
            const float s = (float)i / 15.0f;
            ramp[i] = (s < 0.50f) ? Blend565(c0, c1, s * 2.0f) : Blend565(c1, c2, (s - 0.50f) * 2.0f);
        }
    }

    /** 三次衰减柔滑椭圆体积辉光（步进 2px，纯整型平方根查表）。 */
    void DrawSoftGlowOval(int cx, int cy, int rx, int ry, uint16_t color, uint8_t peak_alpha)
    {
        if (rx <= 0 || ry <= 0 || peak_alpha == 0)
            return;

        for (int dy = -ry; dy <= ry; dy += 2)
        {
            const int ny255 = (abs(dy) * 255) / ry;
            const int r2_255 = 255 - ((ny255 * ny255) >> 8);
            if (r2_255 <= 2)
                continue;

            const int hw = (rx * (int)g_sqrt_lut[r2_255]) >> 8;
            if (hw <= 0)
                continue;

            const int r4_255 = (r2_255 * r2_255) >> 8;
            const int r6_255 = (r4_255 * r2_255) >> 8;
            const uint8_t a_out = (uint8_t)(((int)peak_alpha * r6_255 * 123) >> 16);
            if (a_out >= 3)
                HAL_Blend_Rect(cx - hw, cy + dy, hw * 2, 2, color, a_out);

            const int ihw = (hw * 54) / 100;
            const uint8_t a_in = (uint8_t)(((int)peak_alpha * r4_255 * 143) >> 16);
            if (ihw > 0 && a_in >= 3)
                HAL_Blend_Rect(cx - ihw, cy + dy, ihw * 2, 2, color, a_in);
        }
    }

    void DrawHorizontalBeam(int cx, int cy, int half_len, int half_thick, uint16_t color, uint8_t peak_alpha)
    {
        if (half_len <= 1 || half_thick <= 0 || peak_alpha == 0)
            return;

        constexpr int SEGMENTS = 9;
        for (int s = 0; s < SEGMENTS; ++s)
        {
            const int x0 = (half_len * s) / SEGMENTS;
            const int x1 = (half_len * (s + 1)) / SEGMENTS;
            const int w = x1 - x0;
            if (w <= 0)
                continue;

            const int inv = (SEGMENTS * 2 - 1) - (s * 2); // 17..1
            const int fade255 = (inv * inv * 255) / (SEGMENTS * SEGMENTS * 4);
            const uint8_t alpha = (uint8_t)(((int)peak_alpha * fade255) >> 8);
            if (alpha < 3)
                continue;

            const int th = (half_thick * inv) / (SEGMENTS * 2);
            const int h = th <= 0 ? 1 : th * 2;
            const int y = cy - (h / 2);
            HAL_Blend_Rect(cx + x0, y, w, h, color, alpha);
            HAL_Blend_Rect(cx - x1, y, w, h, color, alpha);
        }
    }

    void DrawCapillaryVein(int x0, int y0, int x1, int y1, float bend, uint16_t col, uint16_t col_dim, int forks)
    {
        constexpr int STEPS = 8;
        int px = x0;
        int py = y0;
        for (int i = 1; i <= STEPS; ++i)
        {
            const int nx = x0 + ((x1 - x0) * i) / STEPS + (int)((FastSin8((i * 280) / STEPS) * (int)(bend * 8.0f)) >> 10);
            const int ny = y0 + ((y1 - y0) * i) / STEPS;
            HAL_Draw_Line(px, py, nx, ny, col);
            if (forks > 0 && (i == 2 || i == 4 || i == 6))
            {
                const int dir = (i & 2) ? 1 : -1;
                const int mx = nx + dir * (4 + forks * 2);
                const int my = ny + 5;
                HAL_Draw_Line(nx, ny, mx, my, col);
                if (forks >= 2)
                    HAL_Draw_Line(mx, my, mx + dir * 4, my + 5, col_dim);
            }
            px = nx;
            py = ny;
        }
    }

    void DrawSculptedTendon(float x0, float y0, float cx, float cy, float x1, float y1,
                            float w0, float w1, int light_x,
                            uint16_t col_dark, uint16_t col_mid, uint16_t col_lit, int steps)
    {
        int prev_x = (int)(x0 + 0.5f);
        int prev_y = (int)(y0 + 0.5f);
        for (int i = 1; i <= steps; ++i)
        {
            const float t = (float)i / (float)steps;
            const float inv = 1.0f - t;
            const float fx = inv * inv * x0 + 2.0f * inv * t * cx + t * t * x1;
            const float fy = inv * inv * y0 + 2.0f * inv * t * cy + t * t * y1;
            const int x = (int)(fx + 0.5f);
            const int y = (int)(fy + 0.5f);
            const int iw = (int)(LerpF(w0, w1, t) + 0.5f);
            const bool lit_right = (light_x > x);

            for (int o = -iw; o <= iw; ++o)
            {
                uint16_t c = col_mid;
                if (iw >= 1)
                {
                    if ((lit_right && o == iw) || (!lit_right && o == -iw))
                        c = col_lit;
                    else if ((lit_right && o == -iw) || (!lit_right && o == iw))
                        c = col_dark;
                }
                HAL_Draw_Line(prev_x + o, prev_y, x + o, y, c);
            }
            prev_x = x;
            prev_y = y;
        }
    }

    /**
     * 高速逐行推送版哥特肉膜拱柱：
     * 每根柱先建 16 阶 RGB565 渐变表，内层循环纯整型查表填入栈上行缓冲，每行一次 HAL_Sprite_PushImage()。
     */
    void DrawPixelVaultPillar(int center_x, int y_top, int y_bot,
                              float top_hw, float mid_hw, float bot_hw,
                              int light_x, int seed_id,
                              uint16_t col_deep, uint16_t col_shadow, uint16_t col_mid,
                              uint16_t col_warm, uint16_t col_rim,
                              float pulse_vein, uint16_t col_vein_pulse, int screen_w)
    {
        if (y_bot <= y_top)
            return;

        uint16_t ramp[16];
        BuildFiveToneRamp(ramp, col_deep, col_shadow, col_mid, col_warm, col_rim);
        const uint16_t vein_col = Blend565(col_deep, col_vein_pulse, pulse_vein);

        const int h = y_bot - y_top;
        const int light_dir = (light_x > center_x) ? 1 : -1;
        uint16_t span[84];

        for (int y = y_top; y <= y_bot; ++y)
        {
            const int t255 = ((y - y_top) * 255) / h;
            float hw = mid_hw;
            if (t255 < 87) // < 0.34
            {
                const float u = SmoothStep(0.0f, 87.0f, (float)t255);
                hw = LerpF(top_hw, mid_hw, u);
            }
            else if (t255 > 158) // > 0.62
            {
                const float u = SmoothStep(158.0f, 255.0f, (float)t255);
                hw = LerpF(mid_hw, bot_hw, u * u);
            }

            const int wob = (FastSin8((t255 * 2) + seed_id * 69) * 3) >> 8;
            const int i_hw = ClampI((int)(hw + 0.5f) + wob, 1, 40);
            const int full_w = i_hw * 2 + 1;
            const int x_left = center_x - i_hw;
            if (x_left >= screen_w || x_left + full_w <= 0)
                continue;

            // 中段正对心核最亮（0..64）
            const int core_band64 = ClampI(64 - (abs(t255 - 110) * 90) / 128, 0, 64);
            const uint16_t edge_rim = Blend565U8(col_warm, col_rim, (uint8_t)(140 + (core_band64 * 115) / 64));
            const int vein_dx = (FastSin8((t255 * 3) / 2 + seed_id * 85) * i_hw * 32) / (127 * 100);
            const int vein_tol = (i_hw >= 14) ? 1 : 0;
            const bool do_pores = (t255 > 173);
            const int pore_thresh = 10800 - ((t255 - 173) * 48);
            const int y_pore_phase = (y * 13 + seed_id * 41) & 255;
            const int y_cos_base = (y * 18) & 255;

            for (int i = 0; i < full_w; ++i)
            {
                const int dx = i - i_hw;
                // 1. 柱脚多孔镂空骨膜
                if (do_pores && abs(dx) * 4 < i_hw * 3)
                {
                    const int p1 = FastSin8(dx * 21 + ((FastSin8(y_pore_phase) * 64) >> 7));
                    const int p2 = FastCos8(y_cos_base - dx * 7);
                    if (p1 * p2 > pore_thresh)
                    {
                        span[i] = col_deep;
                        continue;
                    }
                }

                // 2. 内部心跳脉络（严格留在柱体内部）
                if (abs(dx) * 5 < i_hw * 3 && abs(dx - vein_dx) <= vein_tol)
                {
                    span[i] = vein_col;
                    continue;
                }

                // 3. 边缘 1~2px 锐利暖白背光缘
                if ((light_dir > 0 && dx >= i_hw - 1) || (light_dir < 0 && dx <= -i_hw + 1))
                {
                    span[i] = edge_rim;
                    continue;
                }

                // 4. 连续五阶圆柱受光 + 纵向肌理 + 微粒
                const int nx127 = (dx * 127) / i_hw;
                const int facing255 = ClampI(128 + nx127 * light_dir, 0, 255);
                const int striation = (FastSin8((nx127 * 3) + (FastSin8(t255 + seed_id * 41) >> 2)) * 22) >> 7;
                const int grain = (int)((Hash2D(dx + seed_id * 31, y) & 7U) - 3) * 5;
                const int lit_scale = 194 + core_band64; // 194..258
                const int shade255 = ClampI(((facing255 * lit_scale) >> 8) + striation + grain, 0, 255);
                span[i] = ramp[shade255 >> 4];
            }

            HAL_Sprite_PushImage(x_left, y, full_w, 1, span);
        }
    }

    // ===== 高反差写实调色板：暗红态(Dark, 图2) ↔ 白炽圣殿态(Bright, 图1) =====
    constexpr uint16_t COL_BG_TOP_DARK = Rgb565(12, 6, 7);
    constexpr uint16_t COL_BG_TOP_BRIGHT = Rgb565(250, 224, 162);
    constexpr uint16_t COL_BG_MID_DARK = Rgb565(30, 14, 15);
    constexpr uint16_t COL_BG_MID_BRIGHT = Rgb565(255, 240, 196);
    constexpr uint16_t COL_BG_LOW_DARK = Rgb565(22, 10, 11);
    constexpr uint16_t COL_BG_LOW_BRIGHT = Rgb565(238, 194, 134);

    constexpr uint16_t COL_LACE_DARK = Rgb565(46, 22, 22);
    constexpr uint16_t COL_LACE_BRIGHT = Rgb565(214, 174, 136);

    constexpr uint16_t COL_SKYLIGHT_EDGE_DARK = Rgb565(76, 26, 24);
    constexpr uint16_t COL_SKYLIGHT_EDGE_BRIGHT = Rgb565(226, 122, 76);
    constexpr uint16_t COL_SKYLIGHT_CORE_DARK = Rgb565(124, 46, 36);
    constexpr uint16_t COL_SKYLIGHT_CORE_BRIGHT = Rgb565(255, 206, 142);
    constexpr uint16_t COL_SKYLIGHT_WEB_DARK = Rgb565(36, 16, 17);
    constexpr uint16_t COL_SKYLIGHT_WEB_BRIGHT = Rgb565(118, 66, 56);

    constexpr uint16_t COL_FLOOR_POOL_DARK = Rgb565(24, 11, 12);
    constexpr uint16_t COL_FLOOR_POOL_BRIGHT = Rgb565(74, 40, 38);
    constexpr uint16_t COL_FLOOR_WEB_DARK = Rgb565(82, 42, 38);
    constexpr uint16_t COL_FLOOR_WEB_BRIGHT = Rgb565(198, 142, 118);
    constexpr uint16_t COL_FLOOR_LIT_DARK = Rgb565(156, 76, 54);
    constexpr uint16_t COL_FLOOR_LIT_BRIGHT = Rgb565(252, 212, 164);

    constexpr uint16_t COL_OUTER_DEEP_DARK = Rgb565(20, 10, 11);
    constexpr uint16_t COL_OUTER_DEEP_BRIGHT = Rgb565(74, 42, 40);
    constexpr uint16_t COL_OUTER_SHADOW_DARK = Rgb565(36, 17, 18);
    constexpr uint16_t COL_OUTER_SHADOW_BRIGHT = Rgb565(118, 76, 68);
    constexpr uint16_t COL_OUTER_MID_DARK = Rgb565(68, 34, 32);
    constexpr uint16_t COL_OUTER_MID_BRIGHT = Rgb565(174, 124, 106);
    constexpr uint16_t COL_OUTER_WARM_DARK = Rgb565(114, 62, 50);
    constexpr uint16_t COL_OUTER_WARM_BRIGHT = Rgb565(222, 174, 142);
    constexpr uint16_t COL_OUTER_RIM_DARK = Rgb565(168, 98, 72);
    constexpr uint16_t COL_OUTER_RIM_BRIGHT = Rgb565(255, 224, 180);

    constexpr uint16_t COL_INNER_DEEP_DARK = Rgb565(26, 12, 13);
    constexpr uint16_t COL_INNER_DEEP_BRIGHT = Rgb565(86, 50, 48);
    constexpr uint16_t COL_INNER_SHADOW_DARK = Rgb565(50, 24, 24);
    constexpr uint16_t COL_INNER_SHADOW_BRIGHT = Rgb565(138, 88, 80);
    constexpr uint16_t COL_INNER_MID_DARK = Rgb565(102, 54, 48);
    constexpr uint16_t COL_INNER_MID_BRIGHT = Rgb565(204, 152, 136);
    constexpr uint16_t COL_INNER_WARM_DARK = Rgb565(168, 98, 74);
    constexpr uint16_t COL_INNER_WARM_BRIGHT = Rgb565(242, 198, 162);
    constexpr uint16_t COL_INNER_RIM_DARK = Rgb565(232, 154, 108);
    constexpr uint16_t COL_INNER_RIM_BRIGHT = Rgb565(255, 240, 206);

    constexpr uint16_t COL_HEART_CREVICE_DARK = Rgb565(94, 48, 46);
    constexpr uint16_t COL_HEART_CREVICE_BRIGHT = Rgb565(152, 102, 94);
    constexpr uint16_t COL_HEART_BODY_DARK = Rgb565(196, 138, 126);
    constexpr uint16_t COL_HEART_BODY_BRIGHT = Rgb565(238, 208, 194);
    constexpr uint16_t COL_CORE_GOLD = Rgb565(255, 204, 110);
    constexpr uint16_t COL_CORE_WHITE = Rgb565(255, 252, 238);
    constexpr uint16_t COL_BEAM_WARM = Rgb565(255, 178, 88);
    constexpr uint16_t COL_HARPOON_FIRE = Rgb565(255, 124, 40);

    constexpr uint16_t COL_TENDON_DARK = Rgb565(46, 22, 22);
    constexpr uint16_t COL_TENDON_MID_DARK = Rgb565(98, 56, 52);
    constexpr uint16_t COL_TENDON_MID_BRIGHT = Rgb565(168, 134, 124);
    constexpr uint16_t COL_TENDON_LIT_DARK = Rgb565(168, 114, 98);
    constexpr uint16_t COL_TENDON_LIT_BRIGHT = Rgb565(236, 214, 200);

    constexpr uint16_t COL_CORAL_DARK = Rgb565(126, 48, 44);
    constexpr uint16_t COL_CORAL_BRIGHT = Rgb565(214, 184, 176);

    constexpr uint16_t COL_FG_DEEP = Rgb565(12, 6, 8);
    constexpr uint16_t COL_FG_MID = Rgb565(26, 14, 16);
    constexpr uint16_t COL_FG_BANK_DARK = Rgb565(40, 20, 21);
    constexpr uint16_t COL_FG_BANK_BRIGHT = Rgb565(174, 132, 118);
    constexpr uint16_t COL_FG_VEIN_BLUE = Rgb565(52, 74, 96);
    constexpr uint16_t COL_FG_VEIN_DIM = Rgb565(32, 46, 62);
    constexpr uint16_t COL_FG_RIM_DARK = Rgb565(76, 40, 34);
    constexpr uint16_t COL_FG_RIM_BRIGHT = Rgb565(156, 108, 86);

    constexpr uint16_t COL_LANTERN_IRON = Rgb565(22, 13, 12);
    constexpr uint16_t COL_LANTERN_AMBER = Rgb565(242, 168, 58);
    constexpr uint16_t COL_LANTERN_GLOW = Rgb565(255, 204, 88);
    constexpr uint16_t COL_LANTERN_CORE = Rgb565(255, 250, 208);
    constexpr uint16_t COL_LANTERN_UNLIT_GLASS = Rgb565(44, 28, 26);
    constexpr uint16_t COL_LANTERN_UNLIT_EMBER = Rgb565(92, 46, 30);
}

uint32_t UIWhaleHeart::nextRand()
{
    rng_state_ ^= rng_state_ << 13;
    rng_state_ ^= rng_state_ >> 17;
    rng_state_ ^= rng_state_ << 5;
    return rng_state_;
}

float UIWhaleHeart::nextRandUnit()
{
    return (float)(nextRand() & 0xFFFFU) / 65535.0f;
}

void UIWhaleHeart::initStaticMaps()
{
    // 1. 预计算透视血肉大理石地面脉络场（2px 横向分辨率，覆盖 428px + 视差余量）
    const int floor_y = (height_ * 74) / 100;
    const int floor_h = height_ - floor_y;
    const int rows = floor_h < FLOOR_ROWS ? floor_h : FLOOR_ROWS;
    for (int r = 0; r < rows; ++r)
    {
        const float ty = (float)r / (float)(floor_h > 0 ? floor_h : 1);
        const float persp_z = 1.0f / (0.28f + ty * 0.85f);
        const float fz = persp_z * 2.1f;
        const float sin_fz = sinf(fz * 1.3f) * 1.45f;
        for (int c = 0; c < FLOOR_COLS; ++c)
        {
            const float dx_c = (float)(c * 2 - FLOOR_COLS);
            const float fx = dx_c * persp_z * 0.13f;
            const float m1 = sinf(fx + sin_fz);
            const float m2 = cosf(fz * 1.6f + fx * 0.45f);
            const float ribbon = 1.0f - fabsf(m1 * m2);
            const float web_t = SmoothStep(0.68f, 0.94f, ribbon);
            floor_web_[r][c] = (uint8_t)lroundf(web_t * 255.0f);
        }
    }

    // 2. 预计算左右两片上穹顶蜂窝肉膜天窗（0=外部, 1=叶脉暗网, 2..15=透光亮度档位）
    memset(skylight_map_, 0, sizeof(skylight_map_));
    for (int s_idx = 0; s_idx < 2; ++s_idx)
    {
        const int side = (s_idx == 0) ? -1 : 1;
        for (int dy = -11; dy <= 11; ++dy)
        {
            const int row = dy + 11;
            const float ny = (float)dy / 11.0f;
            const int hw = (int)lroundf(35.0f * sqrtf(ClampF(1.0f - ny * ny, 0.0f, 1.0f)));
            if (hw <= 1)
                continue;
            for (int dx = -hw; dx <= hw; ++dx)
            {
                const int col = dx + 36;
                if (col < 0 || col >= SKYLIGHT_W)
                    continue;
                const float nx = (float)dx / (float)hw;
                const float r2 = ClampF(1.0f - (nx * nx + ny * ny), 0.0f, 1.0f);
                const float cell = fabsf(sinf((float)dx * 0.26f + sinf((float)dy * 0.32f) * 1.3f) *
                                         cosf((float)dy * 0.38f - (float)dx * 0.14f * (float)side));
                if (abs(dx) >= hw - 1 || cell < 0.09f)
                {
                    skylight_map_[s_idx][row][col] = 1;
                }
                else
                {
                    const float grain = ((float)(Hash2D(dx + s_idx * 97, dy + 11) & 3U) - 1.5f) * 0.05f;
                    const int lvl = ClampI((int)lroundf(ClampF(r2 * 1.25f + grain, 0.0f, 1.0f) * 13.0f) + 2, 2, 15);
                    skylight_map_[s_idx][row][col] = (uint8_t)lvl;
                }
            }
        }
    }

    // 3. 预计算远景骨肋回廊孔隙掩码（0=镂空, 1=柔肋, 2=主肋）
    memset(bone_lace_map_, 0, sizeof(bone_lace_map_));
    for (int y = 0; y < 100; ++y)
    {
        for (int dx = -20; dx <= 20; ++dx)
        {
            const int col = dx + 20;
            const bool main_rib = (abs(dx) >= 18) || (abs(dx) <= 1);
            const float organic_web = sinf((float)dx * 0.34f + sinf((float)(y + 6) * 0.14f) * 1.4f) *
                                      cosf((float)(y + 6) * 0.19f - (float)dx * 0.12f);
            if (main_rib)
                bone_lace_map_[y][col] = 2;
            else if (fabsf(organic_web) < 0.13f)
                bone_lace_map_[y][col] = 1;
        }
    }
}

void UIWhaleHeart::respawnEmber(int index, bool random_y)
{
    Ember &e = embers_[index];
    const float w = (float)(width_ > 0 ? width_ : 428);
    const float h = (float)(height_ > 0 ? height_ : 142);
    e.x = LerpF(w * 0.10f, w * 0.90f, nextRandUnit());
    e.y = random_y ? LerpF(6.0f, h - 8.0f, nextRandUnit()) : (h - 4.0f - nextRandUnit() * 18.0f);
    e.vx = LerpF(-5.5f, 5.5f, nextRandUnit());
    e.vy = LerpF(-13.0f, -4.0f, nextRandUnit());
    e.phase = nextRandUnit() * 6.28318f;
    e.speed = (uint8_t)(2 + (nextRand() % 5));
    e.depth = (uint8_t)(nextRand() % 3);
}

void UIWhaleHeart::spawnImpactSparks(float cx, float cy)
{
    for (int i = 0; i < SPARK_COUNT; ++i)
    {
        Spark &s = sparks_[i];
        const float angle = LerpF(0.0f, 6.28318f, nextRandUnit());
        const float speed = LerpF(45.0f, 178.0f, nextRandUnit());
        s.x = cx + LerpF(-5.0f, 5.0f, nextRandUnit());
        s.y = cy + LerpF(-5.0f, 5.0f, nextRandUnit());
        s.vx = cosf(angle) * speed * 1.40f;
        s.vy = sinf(angle) * speed * 0.78f - 16.0f;
        s.max_life = LerpF(0.28f, 0.76f, nextRandUnit());
        s.life = s.max_life;
    }
}

void UIWhaleHeart::reset(int width, int height, uint32_t seed)
{
    EnsureLuts();
    width_ = width > 0 ? width : 0;
    height_ = height > 0 ? height : 0;
    rng_state_ = seed != 0 ? seed : 0x5A17C0DEUL;

    time_seconds_ = 0.0f;
    energy_ = 0.20f;
    surge_energy_ = 0.0f;
    filtered_roll_deg_ = 0.0f;
    filtered_lateral_g_ = 0.0f;
    parallax_px_ = 0.0f;

    beat_phase_ = 0.0f;
    beat_pulse_ = 0.0f;
    vein_wave_ = 1.0f;
    heart_tremor_ = 0.0f;
    lub_fired_in_cycle_ = false;
    dub_fired_in_cycle_ = false;

    harpoon_active_ = false;
    harpoon_impact_done_ = false;
    harpoon_time_ = 0.0f;
    impact_flash_ = 0.0f;
    harpoon_from_left_ = 1;

    if (width_ > 0 && height_ > 0)
        initStaticMaps();

    for (int i = 0; i < EMBER_COUNT; ++i)
        respawnEmber(i, true);
    for (int i = 0; i < SPARK_COUNT; ++i)
        sparks_[i] = Spark{};

    constexpr float LEN_SCALES[LANTERN_COUNT] = {1.15f, 0.85f, 0.92f, 1.22f};
    constexpr float PHASE_OFF[LANTERN_COUNT] = {0.0f, 1.3f, 2.7f, 4.1f};
    for (int i = 0; i < LANTERN_COUNT; ++i)
    {
        lanterns_[i].angle_rad = 0.0f;
        lanterns_[i].angular_vel = 0.0f;
        lanterns_[i].length_scale = LEN_SCALES[i];
        lanterns_[i].phase_offset = PHASE_OFF[i];
    }
}

void UIWhaleHeart::triggerHarpoonStrike()
{
    harpoon_active_ = true;
    harpoon_impact_done_ = false;
    harpoon_time_ = 0.0f;
    harpoon_from_left_ = !harpoon_from_left_;
}

UIWhaleHeartEvents UIWhaleHeart::update(float dt_seconds, const UIWhaleHeartFrameInput &input)
{
    UIWhaleHeartEvents events = {};
    if (width_ <= 0 || height_ <= 0)
        return events;

    const float dt = ClampF(dt_seconds, 0.001f, 0.060f);
    time_seconds_ += dt;

    const float target_roll = input.motion.valid ? ClampF(input.motion.roll_deg, -MAX_ROLL_DEG, MAX_ROLL_DEG) : 0.0f;
    const float target_lat = input.motion.valid ? ClampF(input.motion.lateral_accel_g, -1.5f, 1.5f) : 0.0f;
    filtered_roll_deg_ += (target_roll - filtered_roll_deg_) * ClampF(dt * 6.5f, 0.0f, 1.0f);
    filtered_lateral_g_ += (target_lat - filtered_lateral_g_) * ClampF(dt * 9.0f, 0.0f, 1.0f);
    parallax_px_ = (filtered_roll_deg_ / MAX_ROLL_DEG) * MAX_PARALLAX_PX;

    if (input.motion.valid)
    {
        const float shake = fabsf(input.motion.lateral_accel_g) + fabsf(input.motion.vertical_accel_g);
        if (shake > 0.35f)
            surge_energy_ = ClampF(surge_energy_ + (shake - 0.35f) * dt * 0.45f, 0.0f, 0.65f);
    }

    const float target_e = ClampF(input.target_energy, 0.0f, 1.0f);
    energy_ += (target_e - energy_) * ClampF(dt * 3.2f, 0.0f, 1.0f);
    surge_energy_ = ClampF(surge_energy_ - dt * 0.28f, 0.0f, 1.0f);
    const float total_energy = ClampF(energy_ + surge_energy_, 0.0f, 1.0f);

    const float bpm = LerpF(56.0f, 114.0f, total_energy);
    beat_phase_ += dt * (bpm / 60.0f);
    if (beat_phase_ >= 1.0f)
    {
        beat_phase_ -= floorf(beat_phase_);
        lub_fired_in_cycle_ = false;
        dub_fired_in_cycle_ = false;
    }

    if (!lub_fired_in_cycle_ && beat_phase_ >= 0.04f)
    {
        lub_fired_in_cycle_ = true;
        events.lub_triggered = true;
        vein_wave_ = 0.0f;
    }
    if (!dub_fired_in_cycle_ && beat_phase_ >= 0.25f)
    {
        dub_fired_in_cycle_ = true;
        events.dub_triggered = true;
    }

    const float d_lub = (beat_phase_ - 0.08f) / 0.045f;
    const float d_dub = (beat_phase_ - 0.28f) / 0.055f;
    beat_pulse_ = ClampF(expf(-0.5f * d_lub * d_lub) + 0.62f * expf(-0.5f * d_dub * d_dub), 0.0f, 1.15f);
    vein_wave_ = ClampF(vein_wave_ + dt * LerpF(1.05f, 1.95f, total_energy), 0.0f, 1.0f);
    heart_tremor_ = ClampF(heart_tremor_ - dt * 2.2f, 0.0f, 1.0f);

    if (harpoon_active_)
    {
        harpoon_time_ += dt;
        if (!harpoon_impact_done_ && harpoon_time_ >= HARPOON_FLIGHT_SEC)
        {
            harpoon_impact_done_ = true;
            events.harpoon_impacted = true;
            impact_flash_ = 1.0f;
            heart_tremor_ = 1.0f;
            surge_energy_ = ClampF(surge_energy_ + 0.72f, 0.0f, 1.0f);
            vein_wave_ = 0.0f;
            spawnImpactSparks((float)width_ * 0.5f - parallax_px_ * 0.72f, (float)height_ * 0.42f);
        }
        if (harpoon_time_ >= HARPOON_FLIGHT_SEC + HARPOON_TRAIL_SEC)
            harpoon_active_ = false;
    }
    impact_flash_ = ClampF(impact_flash_ - dt * 3.8f, 0.0f, 1.0f);

    const float gravity_angle = -(filtered_roll_deg_ * PI_F / 180.0f) * 1.15f;
    for (int i = 0; i < LANTERN_COUNT; ++i)
    {
        LanternPendulum &l = lanterns_[i];
        const float idle_sway = sinf(time_seconds_ * (1.25f / l.length_scale) + l.phase_offset) * 0.045f;
        const float target_a = gravity_angle + idle_sway;
        const float k = 19.0f / l.length_scale;
        const float accel = -k * (l.angle_rad - target_a) - 2.6f * l.angular_vel - filtered_lateral_g_ * 4.2f;
        l.angular_vel += accel * dt;
        l.angle_rad = ClampF(l.angle_rad + l.angular_vel * dt, -0.58f, 0.58f);
    }

    const float wind_x = -filtered_roll_deg_ * 0.65f;
    for (int i = 0; i < EMBER_COUNT; ++i)
    {
        Ember &em = embers_[i];
        const float speed_mul = LerpF(0.60f, 1.40f, total_energy);
        const float sway = sinf(time_seconds_ * 1.8f + em.phase) * 6.5f;
        em.x += (em.vx + sway + wind_x * (0.30f + 0.25f * (float)em.depth)) * dt;
        em.y += em.vy * speed_mul * dt;
        if (em.y < -4.0f || em.x < -8.0f || em.x > (float)width_ + 8.0f)
            respawnEmber(i, false);
    }

    for (int i = 0; i < SPARK_COUNT; ++i)
    {
        Spark &s = sparks_[i];
        if (s.life <= 0.0f)
            continue;
        s.life -= dt;
        s.x += s.vx * dt;
        s.y += s.vy * dt;
        s.vx *= (1.0f - dt * 2.1f);
        s.vy += 125.0f * dt;
    }

    events.current_energy = total_energy;
    events.current_bpm = bpm;
    return events;
}

void UIWhaleHeart::drawVaultBackdrop(float e, float pulse, float px) const
{
    const int cx = width_ / 2 - (int)(px * 0.22f);
    const int floor_y = (height_ * 74) / 100; // ~105
    const int w = width_ <= MAX_LINE_W ? width_ : MAX_LINE_W;

    const uint16_t top_col = Blend565(COL_BG_TOP_DARK, COL_BG_TOP_BRIGHT, e);
    const uint16_t mid_col = Blend565(COL_BG_MID_DARK, COL_BG_MID_BRIGHT, e);
    const uint16_t low_col = Blend565(COL_BG_LOW_DARK, COL_BG_LOW_BRIGHT, e);
    const uint16_t lace_lit = Blend565(COL_LACE_DARK, COL_LACE_BRIGHT, e);
    const uint16_t lace_soft = Blend565(COL_BG_MID_DARK, COL_LACE_BRIGHT, e * 0.78f);
    const uint16_t vault_top = Blend565(COL_OUTER_DEEP_DARK, COL_OUTER_DEEP_BRIGHT, e * 0.85f);

    // 预构建天窗 16 阶查表（0 跳过, 1=叶脉网, 2..15=透光肉膜渐变）
    uint16_t sky_lut[16];
    const uint16_t sky_edge = Blend565(COL_SKYLIGHT_EDGE_DARK, COL_SKYLIGHT_EDGE_BRIGHT, ClampF(e * 0.92f + pulse * 0.14f, 0.0f, 1.0f));
    const uint16_t sky_core = Blend565(COL_SKYLIGHT_CORE_DARK, COL_SKYLIGHT_CORE_BRIGHT, ClampF(e + pulse * 0.22f, 0.0f, 1.0f));
    sky_lut[0] = 0;
    sky_lut[1] = Blend565(COL_SKYLIGHT_WEB_DARK, COL_SKYLIGHT_WEB_BRIGHT, e * 0.85f);
    for (int i = 2; i < 16; ++i)
        sky_lut[i] = Blend565U8(sky_edge, sky_core, (uint8_t)(((i - 2) * 255) / 13));

    // 整行合成：天际渐变 + 四条预计算骨肋回廊 + 顶部窄檐 + 两块预计算蜂窝天窗，每行仅推送一次！
    uint16_t row_buf[MAX_LINE_W];
    const int bay_centers[4] = {cx - 94, cx - 156, cx + 94, cx + 156};
    const int bay_hw[4] = {16, 20, 16, 20};
    const int bay_side[4] = {-1, -1, 1, 1};

    for (int y = 0; y < floor_y; ++y)
    {
        const uint16_t bg_c = (y < 7)
                                  ? vault_top
                                  : ((y * 2 < floor_y)
                                         ? Blend565U8(top_col, mid_col, (uint8_t)((y * 510) / floor_y))
                                         : Blend565U8(mid_col, low_col, (uint8_t)(((y * 2 - floor_y) * 255) / floor_y)));
        for (int x = 0; x < w; ++x)
            row_buf[x] = bg_c;

        // 叠加远景骨肋回廊（查表零 sin/cos）
        if (y >= 6 && y - 6 < 100)
        {
            const uint8_t *lace_row = bone_lace_map_[y - 6];
            const int skew_mag = ((y - 6) * 6) / (floor_y - 6);
            for (int b = 0; b < 4; ++b)
            {
                const int hw = bay_hw[b];
                const int bx = bay_centers[b] + skew_mag * bay_side[b];
                int x0 = bx - hw;
                int x1 = bx + hw;
                if (x1 < 0 || x0 >= w)
                    continue;
                if (x0 < 0)
                    x0 = 0;
                if (x1 >= w)
                    x1 = w - 1;
                for (int x = x0; x <= x1; ++x)
                {
                    const int dx = x - bx;
                    const int map_col = (bay_side[b] > 0) ? (dx + 20) : (20 - dx);
                    const uint8_t m = lace_row[map_col];
                    if (m == 2)
                        row_buf[x] = lace_lit;
                    else if (m == 1)
                        row_buf[x] = lace_soft;
                }
            }
        }

        // 叠加两块上穹顶蜂窝透光肉膜天窗（y = 4..26）
        if (y >= 4 && y <= 26)
        {
            const int dy = y - 15;
            const int row = dy + 11;
            const int tilt_abs = (dy * 23) / 20;
            for (int s_idx = 0; s_idx < 2; ++s_idx)
            {
                const int side = (s_idx == 0) ? -1 : 1;
                const int sx = cx + side * 96 + tilt_abs * side;
                const uint8_t *srow = skylight_map_[s_idx][row];
                const int x_base = sx - 36;
                int c0 = 0;
                int c1 = SKYLIGHT_W - 1;
                if (x_base + c0 < 0)
                    c0 = -x_base;
                if (x_base + c1 >= w)
                    c1 = w - 1 - x_base;
                for (int col = c0; col <= c1; ++col)
                {
                    const uint8_t v = srow[col];
                    if (v != 0)
                        row_buf[x_base + col] = sky_lut[v];
                }
            }
        }

        HAL_Sprite_PushImage(0, y, w, 1, row_buf);
    }

    // 中央圣光通道柔和溢光
    const float shaft_strength = ClampF(0.18f + e * 0.65f + pulse * 0.16f, 0.0f, 1.0f);
    const uint16_t shaft_col = Blend565(COL_BEAM_WARM, COL_CORE_WHITE, e * 0.68f);
    DrawSoftGlowOval(cx, floor_y / 2, 74, 58, shaft_col, (uint8_t)(shaft_strength * 72.0f));
    DrawSoftGlowOval(cx, floor_y / 2, 34, 48, COL_CORE_WHITE, (uint8_t)(shaft_strength * 88.0f));
}

void UIWhaleHeart::drawFloor(float e, float pulse, float px) const
{
    const int floor_y = (height_ * 74) / 100; // ~105
    const int floor_h = height_ - floor_y;
    const int cx = width_ / 2 - (int)(px * 0.72f);
    const int w = width_ <= MAX_LINE_W ? width_ : MAX_LINE_W;

    const uint16_t pool_c = Blend565(COL_FLOOR_POOL_DARK, COL_FLOOR_POOL_BRIGHT, e);
    const uint16_t web_c = Blend565(COL_FLOOR_WEB_DARK, COL_FLOOR_WEB_BRIGHT, ClampF(e * 0.85f + pulse * 0.14f, 0.0f, 1.0f));
    const uint16_t lit_c = Blend565(COL_FLOOR_LIT_DARK, COL_FLOOR_LIT_BRIGHT, ClampF(e * 0.88f + pulse * 0.22f, 0.0f, 1.0f));

    uint16_t web_ramp[16];
    for (int i = 0; i < 16; ++i)
        web_ramp[i] = Blend565U8(pool_c, web_c, (uint8_t)((i * 255) / 15));

    const int center_power255 = (int)(ClampF(0.45f + 0.55f * e + pulse * 0.18f, 0.0f, 1.0f) * 255.0f);
    const int lantern_power255 = (int)(SmoothStep(0.18f, 0.85f, e) * 140.0f);
    const int ll_x = cx - 156;
    const int rl_x = cx + 156;
    uint16_t row_buf[MAX_LINE_W];

    for (int r = 0; r < floor_h; ++r)
    {
        const int y = floor_y + r;
        const uint8_t *wrow = floor_web_[r < FLOOR_ROWS ? r : (FLOOR_ROWS - 1)];
        const int center_hw = 42 + (70 * r) / floor_h;
        const int lantern_row_pow = (lantern_power255 * (255 - (r * 115) / floor_h)) >> 8;
        const int bot_fade = (r * 100 > floor_h * 72) ? (((r * 100 - floor_h * 72) * 357) / (floor_h * 28)) : 0;
        const uint8_t bot_fade_u8 = (uint8_t)ClampI(bot_fade, 0, 120);

        for (int x = 0; x < w; ++x)
        {
            const int dx_c = x - cx;
            const int map_c = ClampI((dx_c + FLOOR_COLS) >> 1, 0, FLOOR_COLS - 1);
            const uint8_t wt = wrow[map_c];
            uint16_t c = web_ramp[wt >> 4];

            const int adx = abs(dx_c);
            if (adx < center_hw)
            {
                const int cl = ((center_hw - adx) * 255) / center_hw;
                const int cl2 = (cl * cl) >> 8;
                const int glow = (cl2 * center_power255) >> 8;
                const int blend_t = (glow * (122 + ((wt * 107) >> 8))) >> 8;
                if (blend_t > 4)
                    c = Blend565U8(c, lit_c, (uint8_t)(blend_t > 235 ? 235 : blend_t));
            }

            if (lantern_row_pow > 4)
            {
                const int dl = abs(x - ll_x);
                const int dr = abs(x - rl_x);
                const int dmin = dl < dr ? dl : dr;
                if (dmin < 48)
                {
                    const int nl = ((48 - dmin) * 255) / 48;
                    const int lg = (((nl * nl) >> 8) * lantern_row_pow) >> 8;
                    if (lg > 4)
                        c = Blend565U8(c, COL_LANTERN_GLOW, (uint8_t)lg);
                }
            }

            if (bot_fade_u8 > 0)
                c = Blend565U8(c, COL_FG_DEEP, bot_fade_u8);

            row_buf[x] = c;
        }

        HAL_Sprite_PushImage(0, y, w, 1, row_buf);
    }

    // 前景底缘细密冷灰蓝神经脉络
    int prev_x = 0;
    int prev_y = height_ - 4;
    const int p_off = (int)(px * 1.4f);
    for (int x = 14; x <= width_; x += 14)
    {
        const int ny = height_ - 4 + ((FastSin8(x * 2 + p_off) * 2) >> 7);
        HAL_Draw_Line(prev_x, prev_y, x, ny, COL_FG_VEIN_BLUE);
        if ((x % 42) == 0)
            HAL_Draw_Line(x, ny, x + 7, ny - 3, COL_FG_VEIN_DIM);
        prev_x = x;
        prev_y = ny;
    }
}

void UIWhaleHeart::drawOuterArches(float e, float pulse, float px) const
{
    const int floor_y = (height_ * 74) / 100 + 5;
    const int cx = width_ / 2 - (int)(px * 0.52f);

    const uint16_t deep = Blend565(COL_OUTER_DEEP_DARK, COL_OUTER_DEEP_BRIGHT, e);
    const uint16_t shadow = Blend565(COL_OUTER_SHADOW_DARK, COL_OUTER_SHADOW_BRIGHT, e);
    const uint16_t mid = Blend565(COL_OUTER_MID_DARK, COL_OUTER_MID_BRIGHT, e);
    const uint16_t warm = Blend565(COL_OUTER_WARM_DARK, COL_OUTER_WARM_BRIGHT, ClampF(e + pulse * 0.14f, 0.0f, 1.0f));
    const uint16_t rim = Blend565(COL_OUTER_RIM_DARK, COL_OUTER_RIM_BRIGHT, ClampF(e + pulse * 0.22f, 0.0f, 1.0f));
    const float outer_wave = ClampF(1.0f - fabsf(vein_wave_ - 0.68f) * 4.2f, 0.0f, 1.0f) * (0.45f + 0.55f * e);

    for (int side = -1; side <= 1; side += 2)
    {
        const int pillar_x = cx + side * 126;
        DrawPixelVaultPillar(pillar_x, 0, floor_y, 20.0f, 8.5f, 20.0f,
                             cx, side > 0 ? 11 : 12,
                             deep, shadow, mid, warm, rim, outer_wave, COL_CORE_GOLD, width_);

        const int arch_cx = cx + side * 158;
        for (int y = 0; y < 30; ++y)
        {
            const int idx = ClampI((y * 255 * 2 - (y * y * 255) / 30) / 30, 0, 255);
            const int open_hw = (28 * (int)g_sqrt_lut[idx]) >> 8;
            const int inner_edge = arch_cx - side * open_hw;
            const int col_edge = pillar_x + side * 6;
            const int x0 = (side > 0) ? col_edge : inner_edge;
            const int x1 = (side > 0) ? inner_edge : col_edge;
            if (x1 > x0)
            {
                HAL_Fill_Rect(x0, y, x1 - x0, 1, shadow);
                HAL_Draw_Pixel(inner_edge, y, rim);
                HAL_Draw_Pixel(inner_edge - side, y, mid);
            }
        }
    }
}

void UIWhaleHeart::drawInnerArchPillars(float e, float pulse, float px) const
{
    const int floor_y = (height_ * 74) / 100 + 7;
    const int cx = width_ / 2 - (int)(px * 0.78f);

    const uint16_t deep = Blend565(COL_INNER_DEEP_DARK, COL_INNER_DEEP_BRIGHT, e);
    const uint16_t shadow = Blend565(COL_INNER_SHADOW_DARK, COL_INNER_SHADOW_BRIGHT, e);
    const uint16_t mid = Blend565(COL_INNER_MID_DARK, COL_INNER_MID_BRIGHT, e);
    const uint16_t warm = Blend565(COL_INNER_WARM_DARK, COL_INNER_WARM_BRIGHT, ClampF(e * 0.85f + pulse * 0.18f, 0.0f, 1.0f));
    const uint16_t rim = Blend565(COL_INNER_RIM_DARK, COL_INNER_RIM_BRIGHT, ClampF(e * 0.85f + pulse * 0.28f, 0.0f, 1.0f));
    const float inner_wave = ClampF(1.0f - fabsf(vein_wave_ - 0.24f) * 4.0f, 0.0f, 1.0f) * (0.55f + 0.45f * e);

    for (int side = -1; side <= 1; side += 2)
    {
        const int pillar_x = cx + side * 62;
        DrawPixelVaultPillar(pillar_x, 0, floor_y, 24.0f, 11.5f, 27.0f,
                             cx, side > 0 ? 21 : 22,
                             deep, shadow, mid, warm, rim, inner_wave, COL_CORE_WHITE, width_);

        const int mid_arch_x = cx + side * 94;
        for (int y = 0; y < 31; ++y)
        {
            const int idx = ClampI((y * 255 * 2 - (y * y * 255) / 31) / 31, 0, 255);
            const int open_hw = (23 * (int)g_sqrt_lut[idx]) >> 8;
            const int edge_in = mid_arch_x - side * open_hw;
            const int col_edge = pillar_x + side * 8;
            const int x0 = (side > 0) ? col_edge : edge_in;
            const int x1 = (side > 0) ? edge_in : col_edge;
            if (x1 > x0)
            {
                HAL_Fill_Rect(x0, y, x1 - x0, 1, shadow);
                HAL_Draw_Pixel(edge_in, y, warm);
                HAL_Draw_Pixel(edge_in - side, y, mid);
            }
        }
    }

    const int arch_span = 53;
    for (int y = 0; y < 25; ++y)
    {
        const int idx = ClampI((y * 255 * 2 - (y * y * 255) / 25) / 25, 0, 255);
        const int opening_hw = (arch_span * (int)g_sqrt_lut[idx]) >> 8;
        const int left_fill_x = cx - 72;
        const int left_fill_w = (cx - opening_hw) - left_fill_x;
        const int right_fill_x = cx + opening_hw;
        const int right_fill_w = (cx + 72) - right_fill_x;
        if (left_fill_w > 0)
        {
            HAL_Fill_Rect(left_fill_x, y, left_fill_w, 1, shadow);
            HAL_Fill_Rect(cx - opening_hw - 5, y, 3, 1, mid);
            HAL_Fill_Rect(cx - opening_hw - 2, y, 2, 1, rim);
        }
        if (right_fill_w > 0)
        {
            HAL_Fill_Rect(right_fill_x, y, right_fill_w, 1, shadow);
            HAL_Fill_Rect(cx + opening_hw + 2, y, 3, 1, mid);
            HAL_Fill_Rect(cx + opening_hw, y, 2, 1, rim);
        }
    }
}

void UIWhaleHeart::drawCoralSprouts(float e, float px) const
{
    const int cx = width_ / 2 - (int)(px * 0.78f);
    const int base_y = (height_ * 74) / 100 + 6;
    const uint16_t col_stem = Blend565(COL_CORAL_DARK, COL_CORAL_BRIGHT, e);
    const uint16_t col_tip = Blend565(COL_INNER_WARM_DARK, COL_CORE_WHITE, ClampF(e * 0.85f + 0.15f, 0.0f, 1.0f));

    constexpr int OFFSETS[4] = {-96, -84, 84, 96};
    constexpr int HEIGHTS[4] = {10, 7, 8, 11};
    for (int i = 0; i < 4; ++i)
    {
        const int sx = cx + OFFSETS[i];
        const int h = HEIGHTS[i];
        HAL_Draw_Line(sx, base_y, sx - 2, base_y - h, col_stem);
        HAL_Draw_Line(sx, base_y, sx + 2, base_y - (h - 2), col_stem);
        HAL_Draw_Line(sx - 1, base_y - h / 2, sx - 4, base_y - h + 2, col_stem);
        HAL_Draw_Pixel(sx - 2, base_y - h, col_tip);
        HAL_Draw_Pixel(sx + 2, base_y - (h - 2), col_tip);
        HAL_Draw_Pixel(sx - 4, base_y - h + 2, col_tip);
    }
}

void UIWhaleHeart::drawHeartAssembly(float e, float pulse, float px) const
{
    const float tremor_x = (heart_tremor_ > 0.01f) ? sinf(time_seconds_ * 92.0f) * heart_tremor_ * 3.6f : 0.0f;
    const float tremor_y = (heart_tremor_ > 0.01f) ? cosf(time_seconds_ * 78.0f) * heart_tremor_ * 2.0f : 0.0f;
    const float cx = (float)width_ * 0.5f - px * 0.72f + tremor_x;
    const float cy = (float)height_ * 0.445f + tremor_y - pulse * 1.4f;
    const float scale = 1.0f + pulse * LerpF(0.055f, 0.105f, e) + heart_tremor_ * 0.04f;
    const int icx = (int)(cx + 0.5f);
    const int icy = (int)(cy + 0.5f);

    const uint16_t tendon_mid = Blend565(COL_TENDON_MID_DARK, COL_TENDON_MID_BRIGHT, e);
    const uint16_t tendon_lit = Blend565(COL_TENDON_LIT_DARK, COL_TENDON_LIT_BRIGHT, e);
    const uint16_t heart_crevice = Blend565(COL_HEART_CREVICE_DARK, COL_HEART_CREVICE_BRIGHT, e);
    const uint16_t heart_salmon = Blend565(Rgb565(178, 92, 80), Rgb565(224, 148, 128), e);
    const uint16_t heart_body = Blend565(COL_HEART_BODY_DARK, COL_HEART_BODY_BRIGHT, ClampF(e * 0.85f + pulse * 0.18f, 0.0f, 1.0f));
    const uint16_t heart_cream = Blend565(Rgb565(244, 214, 178), Rgb565(255, 240, 206), ClampF(e * 0.75f + pulse * 0.25f, 0.0f, 1.0f));
    const uint16_t heart_peak = Blend565(heart_cream, COL_CORE_WHITE, 0.72f);
    const uint16_t outer_outline = Blend565(COL_TENDON_DARK, heart_crevice, 0.42f + e * 0.24f);

    uint16_t lower_ramp[16];
    uint16_t upper_ramp[16];
    BuildThreeToneRamp(lower_ramp, COL_TENDON_DARK, heart_salmon, heart_body);
    BuildThreeToneRamp(upper_ramp, heart_body, heart_cream, heart_peak);

    // 1. 下方双锚定细韧带 + 地面微小锚点投影
    const float floor_anchor_y = (float)height_ * 0.82f;
    HAL_Blend_Rect(icx - 20, (int)floor_anchor_y, 40, 3, COL_FG_DEEP, 92);
    for (int side = -1; side <= 1; side += 2)
    {
        const float top_x = cx + (float)side * 6.5f * scale;
        const float top_y = cy + 23.0f * scale;
        const float bot_x = cx + (float)side * 14.5f;
        DrawSculptedTendon(top_x, top_y,
                           (top_x + bot_x) * 0.5f - (float)side * 1.0f, (top_y + floor_anchor_y) * 0.5f,
                           bot_x, floor_anchor_y,
                           1.3f, 2.1f, icx, COL_TENDON_DARK, tendon_mid, tendon_lit, 8);
        const int ibx = (int)(bot_x + 0.5f);
        const int ify = (int)(floor_anchor_y + 0.5f);
        HAL_Draw_Line(ibx, ify - 3, ibx + side * 7, ify + 3, tendon_lit);
        HAL_Draw_Line(ibx, ify - 2, ibx + side * 3, ify + 4, tendon_mid);
        HAL_Draw_Line(ibx, ify - 2, ibx - side * 4, ify + 2, COL_TENDON_DARK);
    }

    // 2. 顶部垂落的修长悬吊动脉群与斜拉筋腱
    const float tension = pulse * 1.6f;
    DrawSculptedTendon(cx + 1.5f, 0.0f, cx - 3.0f + tremor_x * 0.3f, cy * 0.38f, cx + 1.0f, cy - 16.0f * scale,
                       4.6f, 2.8f, icx + 6, COL_TENDON_DARK, tendon_mid, tendon_lit, 9);
    DrawSculptedTendon(cx - 9.0f * scale, cy - 19.0f * scale, cx - 11.5f * scale, cy - 32.0f, cx - 16.0f, 0.0f,
                       2.5f, 1.8f, icx, COL_TENDON_DARK, tendon_mid, tendon_lit, 8);
    DrawSculptedTendon(cx + 8.5f * scale, cy - 18.0f * scale, cx + 12.0f * scale, cy - 32.0f, cx + 17.0f, 0.0f,
                       2.4f, 1.7f, icx, COL_TENDON_DARK, tendon_mid, tendon_lit, 8);
    for (int side = -1; side <= 1; side += 2)
    {
        DrawSculptedTendon(cx + (float)side * 19.5f * scale, cy - 26.0f * scale,
                           cx + (float)side * (31.0f - tension), cy - 42.0f,
                           cx + (float)side * 58.0f, 0.0f,
                           2.2f, 1.4f, icx, COL_TENDON_DARK, tendon_mid, heart_body, 9);
        DrawSculptedTendon(cx + (float)side * 16.5f * scale, cy - 18.0f * scale,
                           cx + (float)side * 25.0f, cy - 36.0f,
                           cx + (float)side * 38.0f, 0.0f,
                           1.7f, 1.0f, icx, COL_TENDON_DARK, tendon_mid, tendon_lit, 8);
    }

    // 3. 藏在修长双翼之间的暗影弯曲主动脉褶皱（行缓冲批量推送）
    uint16_t arch_span[32];
    for (int dy = -25; dy <= -8; ++dy)
    {
        const int u255 = ((dy + 25) * 255) / 17;
        const int arch_cx = icx + ((FastSin8((u255 * 140) >> 8) * 3) >> 7) - 1;
        const int hw = ClampI((int)(LerpF(3.5f, 9.5f, (float)g_sqrt_lut[u255] / 255.0f) * scale), 1, 14);
        const int y = icy + (int)((float)dy * scale);
        const int full_w = hw * 2 + 1;
        const int bounce = (u255 > 128) ? ((u255 - 128) * 102) / 127 : 0;
        for (int i = 0; i < full_w; ++i)
        {
            const int dx = i - hw;
            const int nx255 = (dx * 255) / hw;
            const int nz255 = g_sqrt_lut[ClampI(255 - ((nx255 * nx255) >> 8), 0, 255)];
            const int fold = (FastSin8((nx255 * 4) / 5 + ((u255 * 195) >> 8)) * 56) >> 7;
            const int lum = ClampI(46 + ((nz255 * 88) >> 8) + fold + bounce, 0, 230);
            arch_span[i] = (lum < 112)
                               ? Blend565U8(COL_TENDON_DARK, heart_crevice, (uint8_t)((lum * 255) / 112))
                               : Blend565U8(heart_crevice, heart_body, (uint8_t)(((lum - 112) * 255) / 118));
        }
        HAL_Sprite_PushImage(arch_cx - hw, y, full_w, 1, arch_span);
    }

    // 4. 修长挺拔的解剖白鲸心脏主体（高约 58px × 宽约 38px，无圆球感，纯整型查表 + 行段批量推入）
    const int top_dy = (int)(-32.0f * scale);
    const int bot_dy = (int)(26.5f * scale);
    const float rx_max = 19.2f * scale;
    const int pulse_boost = (int)((0.86f + pulse * 0.24f) * 255.0f);
    const uint8_t wing_rim_alpha = (uint8_t)ClampI((int)((0.58f + pulse * 0.25f) * 255.0f), 0, 255);

    uint16_t heart_span[64];
    for (int dy = top_dy; dy <= bot_dy; ++dy)
    {
        const int iy = icy + dy;
        const float ny = (dy < 0)
                             ? ((float)dy / (float)(-top_dy))
                             : ((float)dy / (float)bot_dy);

        float outer_hw = 0.0f;
        if (ny >= 0.0f)
        {
            outer_hw = rx_max * powf(ClampF(1.0f - powf(ny, 1.85f), 0.0f, 1.0f), 0.56f);
        }
        else
        {
            const float u = -ny;
            outer_hw = rx_max * (1.0f - 0.08f * sinf(u * PI_F) + 0.09f * u * u);
        }

        const int ny_idx = (int)((ny + 1.0f) * 128.0f);
        const float scallop_l = 1.0f + (float)FastSin8((ny_idx * 42) >> 4) * (0.048f / 127.0f);
        const float scallop_r = 1.0f + (float)FastCos8((ny_idx * 39) >> 4) * (0.048f / 127.0f);
        const int ix_min = ClampI((int)(-outer_hw * scallop_l), -30, 0);
        const int ix_max = ClampI((int)(outer_hw * scallop_r), 0, 30);
        if (ix_max <= ix_min + 1)
            continue;

        const float cleft_u = ClampF((-ny - 0.24f) / 0.76f, 0.0f, 1.0f);
        const int cleft_hw = (cleft_u > 0.0f)
                                 ? (int)(LerpF(0.0f, outer_hw - 1.8f * scale, powf(cleft_u, 0.74f)))
                                 : -1;
        const int i_outer_hw = outer_hw > 1.0f ? (int)outer_hw : 1;
        const int ny255 = (int)(ny * 255.0f);
        const int ny_shift_core = (int)((ny + 0.06f) * 293.0f); // * 1.15 * 255
        const bool is_bottom_cap = (ny > 0.96f);

        auto shadeHeartPixel = [&](int dx) -> uint16_t
        {
            if (dx == ix_min || dx == ix_max || is_bottom_cap)
                return outer_outline;

            const int nx255 = ClampI((dx * 255) / i_outer_hw, -255, 255);
            const int nz255 = g_sqrt_lut[ClampI(255 - ((nx255 * nx255 * 9) / 2560), 0, 255)];

            // 距心核发光中心距离（纯整型平方近似）
            const int dcx = (nx255 * 230) >> 8;
            const int dist2 = (dcx * dcx + ny_shift_core * ny_shift_core) >> 8;
            const int core_dist = (dist2 < 255) ? (int)g_sqrt_lut[dist2] : 255;
            const int core_glow = (core_dist < 235) ? ((235 - core_dist) * 255) / 235 : 0;

            const int c1 = FastSin8(((ny255 * 81) >> 8) + ((nx255 * 19) >> 8));
            const int c2 = FastSin8(((ny255 * 71) >> 8) - ((nx255 * 20) >> 8) + 49);
            const int ridge = (c1 > c2) ? c1 : c2;
            const int feather = 41 - ((abs(nx255) * 36) >> 8) + ((FastSin8((nx255 * 3) + (ny255 >> 1)) * 20) >> 7);
            const int lower_zone = ClampI(((ny255 - (feather - 61)) * 255) / 148, 0, 255);
            const int grain = (int)((Hash2D(dx + 61, dy + 47) & 7U) - 3) * 5;

            const int belly_lum = ClampI(56 + ((nz255 * 122) >> 8) - ((ny255 * 56) >> 8) + ((ridge * 86) >> 7) + grain, 0, 255);
            const int upper_fib = (FastSin8(((nx255 * 44) >> 8) - ((ny255 * 34) >> 8)) * 36) >> 7;
            const int upper_lum = ClampI(97 + ((nz255 * 122) >> 8) + upper_fib + grain, 0, 255);

            uint16_t c = Blend565U8(upper_ramp[upper_lum >> 4], lower_ramp[belly_lum >> 4], (uint8_t)lower_zone);

            if (cleft_hw >= 0 && (abs(dx) - cleft_hw) <= 2)
                c = Blend565U8(c, COL_CORE_WHITE, wing_rim_alpha);

            if (core_glow > 10)
            {
                const int g2 = (core_glow * core_glow) >> 8;
                const uint16_t glow_c = (g2 > 118) ? COL_CORE_WHITE : COL_CORE_GOLD;
                const int ga = ClampI((((g2 * pulse_boost) >> 8) * (255 - ((lower_zone * 140) >> 8))) >> 8, 0, 255);
                c = Blend565U8(c, glow_c, (uint8_t)ga);
            }
            return c;
        };

        if (cleft_hw < 0)
        {
            // 中下实体心囊：整行一次 HAL_Sprite_PushImage 批量推送！
            const int full_w = ix_max - ix_min + 1;
            for (int i = 0; i < full_w; ++i)
                heart_span[i] = shadeHeartPixel(ix_min + i);
            HAL_Sprite_PushImage(icx + ix_min, iy, full_w, 1, heart_span);
        }
        else
        {
            // 上部 V 形双翼：含精致镂空小孔，只绘制有效翼段
            for (int side = -1; side <= 1; side += 2)
            {
                const int x_start = (side < 0) ? ix_min : cleft_hw;
                const int x_end = (side < 0) ? -cleft_hw : ix_max;
                if (x_end < x_start)
                    continue;
                const int span_w = x_end - x_start + 1;
                if (cleft_u <= 0.35f)
                {
                    for (int i = 0; i < span_w; ++i)
                        heart_span[i] = shadeHeartPixel(x_start + i);
                    HAL_Sprite_PushImage(icx + x_start, iy, span_w, 1, heart_span);
                }
                else
                {
                    for (int dx = x_start; dx <= x_end; ++dx)
                    {
                        const int adx = abs(dx);
                        const int wing_span = i_outer_hw - cleft_hw + 1;
                        const int wing_u255 = ((adx - cleft_hw) * 255) / (wing_span > 0 ? wing_span : 1);
                        if (wing_u255 > 66 && wing_u255 < 188)
                        {
                            if (FastSin8(dx * 26 + dy * 10) * FastCos8(dy * 18) > 10600)
                                continue;
                        }
                        HAL_Draw_Pixel(icx + dx, iy, shadeHeartPixel(dx));
                    }
                }
            }
        }
    }

    // 5. 修长下心室表面斜缠的象牙白/浅粉编织筋膜绳束
    for (int i = 0; i < 4; ++i)
    {
        const float y0 = cy + (3.0f + (float)i * 4.8f) * scale;
        const float y1 = cy + (7.5f + (float)i * 4.4f) * scale;
        const float span_f = (16.5f - (float)i * 3.1f) * scale;
        const float dir = (i & 1) ? -1.0f : 1.0f;
        const float mid_y = 0.5f * (y0 + y1) + 3.8f * scale;
        DrawSculptedTendon(cx - dir * span_f, y0 + 1.0f, cx, mid_y + 1.3f, cx + dir * span_f * 0.86f, y1 + 1.0f,
                           0.55f, 0.35f, icx, COL_TENDON_DARK, heart_crevice, heart_crevice, 6);
        DrawSculptedTendon(cx - dir * span_f, y0, cx, mid_y, cx + dir * span_f * 0.86f, y1,
                           0.45f, 0.30f, icx, heart_salmon, heart_body, heart_cream, 6);
    }

    // 6. 心胸中央脉动炽白心核
    const int core_y = icy - (int)(3.0f * scale);
    const int core_rx = (int)LerpF(6.0f, 9.5f, e * 0.55f + pulse * 0.45f);
    const int core_ry = (int)LerpF(9.0f, 13.5f, e * 0.55f + pulse * 0.45f);
    DrawSoftGlowOval(icx, core_y, core_rx + 6, core_ry + 5, COL_CORE_GOLD, 175);
    DrawSoftGlowOval(icx, core_y, core_rx, core_ry, COL_CORE_WHITE, 236);
    HAL_Draw_Line(icx, core_y - core_ry / 2, icx - 1, core_y + core_ry / 2, COL_CORE_WHITE);
    HAL_Draw_Line(icx - 3, core_y - 1, icx + 3, core_y - 1, COL_CORE_WHITE);
}

void UIWhaleHeart::drawCoreGlowAndBeams(float e, float pulse, float px) const
{
    const float tremor_x = (heart_tremor_ > 0.01f) ? sinf(time_seconds_ * 92.0f) * heart_tremor_ * 3.6f : 0.0f;
    const int cx = width_ / 2 - (int)(px * 0.72f - tremor_x);
    const int cy = (int)((float)height_ * 0.415f - pulse * 1.4f);

    const float glow_power = ClampF(0.45f + e * 0.48f + pulse * 0.24f, 0.0f, 1.15f);
    const int outer_rx = (int)(LerpF(46.0f, 78.0f, e) + pulse * 10.0f);
    const int outer_ry = (int)(LerpF(26.0f, 44.0f, e) + pulse * 6.0f);
    DrawSoftGlowOval(cx, cy, outer_rx, outer_ry, COL_BEAM_WARM, (uint8_t)(glow_power * 76.0f));
    DrawSoftGlowOval(cx, cy, outer_rx / 2, outer_ry / 2, COL_CORE_WHITE, (uint8_t)(glow_power * 112.0f));

    const int main_len = (int)(LerpF(82.0f, 162.0f, e) + pulse * 28.0f);
    DrawHorizontalBeam(cx, cy, main_len, 4, COL_BEAM_WARM, (uint8_t)(LerpF(100.0f, 156.0f, e) + pulse * 28.0f));
    DrawHorizontalBeam(cx, cy, (main_len * 74) / 100, 1, COL_CORE_WHITE, (uint8_t)(LerpF(130.0f, 200.0f, e) + pulse * 30.0f));

    const int drift = (FastSin8((int)(time_seconds_ * 57.0f)) * 3) >> 7;
    DrawHorizontalBeam(cx + drift, cy - 5, (main_len * 62) / 100, 1, COL_CORE_GOLD,
                       (uint8_t)LerpF(48.0f, 94.0f, e));
    DrawHorizontalBeam(cx - drift, cy + 6, (main_len * 54) / 100, 1, COL_BEAM_WARM,
                       (uint8_t)LerpF(42.0f, 84.0f, e));
}

void UIWhaleHeart::drawLanterns(float e, float pulse, float px) const
{
    const float lit = SmoothStep(0.10f, 0.85f, e);

    struct LanternSpec
    {
        float base_x;
        float anchor_y;
        float chain_len;
        float parallax_mul;
        int half_w;
        int height;
        bool hanging;
    };

    const float mid_x = (float)width_ * 0.5f;
    const LanternSpec specs[LANTERN_COUNT] = {
        {mid_x - 158.0f, 94.0f, 6.0f, 1.02f, 6, 13, false},
        {mid_x - 62.0f, 69.0f, 9.0f, 0.78f, 3, 7, true},
        {mid_x + 62.0f, 69.0f, 9.0f, 0.78f, 3, 7, true},
        {mid_x + 158.0f, 94.0f, 6.0f, 1.02f, 6, 13, false},
    };

    for (int i = 0; i < LANTERN_COUNT; ++i)
    {
        const LanternSpec &sp = specs[i];
        const LanternPendulum &p = lanterns_[i];
        const float flicker = 0.88f + 0.12f * sinf(time_seconds_ * (7.5f + (float)i * 2.1f) + p.phase_offset);
        const float brightness = ClampF(lit * flicker + pulse * 0.08f * lit, 0.0f, 1.0f);

        const float ax = sp.base_x - px * sp.parallax_mul;
        const float ay = sp.anchor_y;
        const float swing = sp.hanging ? p.angle_rad : (p.angle_rad * 0.16f);
        const int ibx = (int)(ax + sinf(swing) * sp.chain_len + 0.5f);
        const int iby = (int)(ay + cosf(swing) * sp.chain_len + 0.5f);

        if (sp.hanging)
        {
            const int bracket_dir = (i == 1) ? -1 : 1;
            const int iax = (int)(ax + 0.5f);
            const int iay = (int)(ay + 0.5f);
            HAL_Draw_Line(iax + bracket_dir * 5, iay - 2, iax, iay, COL_LANTERN_IRON);
            HAL_Draw_Line(iax, iay, ibx, iby, COL_LANTERN_IRON);
        }

        if (brightness > 0.03f)
        {
            const int glow_r = sp.hanging ? 15 : 28;
            DrawSoftGlowOval(ibx, iby + sp.height / 2, glow_r, (glow_r * 84) / 100,
                             COL_LANTERN_GLOW, (uint8_t)(brightness * (sp.hanging ? 76.0f : 108.0f)));
        }

        const int top_y = iby;
        const int bot_y = iby + sp.height;
        HAL_Fill_Triangle(ibx, top_y - (sp.hanging ? 4 : 6),
                          ibx - sp.half_w - 2, top_y,
                          ibx + sp.half_w + 2, top_y, COL_LANTERN_IRON);
        HAL_Draw_Pixel(ibx, top_y - (sp.hanging ? 5 : 7),
                       Blend565(COL_INNER_MID_DARK, COL_LANTERN_AMBER, brightness));

        const uint16_t glass_edge = Blend565(COL_LANTERN_UNLIT_GLASS, COL_LANTERN_AMBER, brightness);
        const uint16_t glass_mid = Blend565(COL_LANTERN_UNLIT_GLASS, COL_LANTERN_GLOW, brightness);
        const uint16_t core_col = Blend565(COL_LANTERN_UNLIT_EMBER, COL_LANTERN_CORE, brightness);

        HAL_Fill_Rect(ibx - sp.half_w, top_y, sp.half_w * 2 + 1, sp.height, glass_edge);
        if (sp.half_w >= 4)
        {
            HAL_Fill_Rect(ibx - sp.half_w + 1, top_y + 1, (sp.half_w - 1) * 2 + 1, sp.height - 2, glass_mid);
            HAL_Fill_Rect(ibx - sp.half_w + 3, top_y + 3, (sp.half_w - 3) * 2 + 1, sp.height - 5, core_col);
            HAL_Draw_Line(ibx - sp.half_w, top_y + 4, ibx + sp.half_w, top_y + 4, COL_LANTERN_IRON);
            HAL_Draw_Line(ibx - sp.half_w, top_y + 2, ibx, bot_y, COL_LANTERN_IRON);
            HAL_Draw_Line(ibx + sp.half_w, top_y + 2, ibx, bot_y, COL_LANTERN_IRON);
        }
        else
        {
            HAL_Fill_Rect(ibx - 1, top_y + 2, 3, sp.height - 3, core_col);
        }

        HAL_Draw_Line(ibx - sp.half_w, top_y, ibx - sp.half_w, bot_y, COL_LANTERN_IRON);
        HAL_Draw_Line(ibx + sp.half_w, top_y, ibx + sp.half_w, bot_y, COL_LANTERN_IRON);
        HAL_Draw_Line(ibx, top_y, ibx, bot_y, COL_LANTERN_IRON);
        HAL_Fill_Rect(ibx - sp.half_w - 2, bot_y, sp.half_w * 2 + 5, 2, COL_LANTERN_IRON);
    }
}

void UIWhaleHeart::drawEmbers(float e, float pulse, float px) const
{
    const int base_lum = (int)((0.28f + e * 0.36f + pulse * 0.16f) * 255.0f);
    const uint16_t halo = Blend565U8(COL_BG_MID_DARK, COL_BEAM_WARM, 148);

    for (int i = 0; i < EMBER_COUNT; ++i)
    {
        const Ember &em = embers_[i];
        const float p_mul = (em.depth == 0) ? 0.36f : (em.depth == 1 ? 0.72f : 1.04f);
        const int x = (int)(em.x - px * p_mul);
        const int y = (int)em.y;
        if (x < 1 || x >= width_ - 1 || y < 1 || y >= height_ - 1)
            continue;

        const int s_idx = (int)(time_seconds_ * (float)em.speed * 38.7f + em.phase * 40.74f);
        const int s255 = 128 + FastSin8(s_idx);
        const int s2 = (s255 * s255) >> 8;
        const int sparkle = (s2 * s2) >> 8;
        const uint8_t lum = (uint8_t)ClampI(base_lum + ((sparkle * 140) >> 8), 30, 255);

        const uint16_t base = (em.depth == 0) ? COL_BEAM_WARM : ((em.depth == 1) ? COL_CORE_GOLD : COL_CORE_WHITE);
        HAL_Draw_Pixel(x, y, Blend565U8(COL_BG_MID_DARK, base, lum));

        if (sparkle > 214 && em.depth >= 1)
        {
            HAL_Draw_Pixel(x, y - 1, halo);
            if (sparkle > 235 && em.depth == 2)
            {
                HAL_Draw_Pixel(x - 1, y, halo);
                HAL_Draw_Pixel(x + 1, y, halo);
            }
        }
    }
}

void UIWhaleHeart::drawHarpoonAndSparks(float px) const
{
    const float cx = (float)width_ * 0.5f - px * 0.72f;
    const float cy = (float)height_ * 0.415f;

    if (impact_flash_ > 0.03f)
    {
        DrawSoftGlowOval((int)cx, (int)cy,
                         (int)LerpF(92.0f, 192.0f, impact_flash_),
                         (int)LerpF(48.0f, 84.0f, impact_flash_),
                         COL_CORE_WHITE, (uint8_t)(impact_flash_ * 175.0f));
    }

    if (harpoon_active_)
    {
        const float start_x = harpoon_from_left_ ? 26.0f : (float)(width_ - 26);
        const float start_y = (float)height_ - 14.0f;
        const float flight_t = ClampF(harpoon_time_ / HARPOON_FLIGHT_SEC, 0.0f, 1.0f);
        const float trail_fade = (harpoon_time_ <= HARPOON_FLIGHT_SEC)
                                     ? 1.0f
                                     : ClampF(1.0f - (harpoon_time_ - HARPOON_FLIGHT_SEC) / HARPOON_TRAIL_SEC, 0.0f, 1.0f);

        const int tip_x = (int)LerpF(start_x, cx, flight_t);
        const int tip_y = (int)LerpF(start_y, cy, flight_t);
        const float tail_t = ClampF(flight_t - 0.65f, 0.0f, 1.0f);
        const int tail_x = (int)LerpF(start_x, cx, tail_t);
        const int tail_y = (int)LerpF(start_y, cy, tail_t);

        const uint16_t fire_c = Blend565(COL_BG_MID_DARK, COL_HARPOON_FIRE, trail_fade);
        const uint16_t gold_c = Blend565(COL_HARPOON_FIRE, COL_CORE_GOLD, trail_fade);
        const uint16_t core_c = Blend565(COL_CORE_GOLD, COL_CORE_WHITE, trail_fade);

        for (int dy = -2; dy <= 2; ++dy)
        {
            const uint16_t c = (dy == 0) ? core_c : ((abs(dy) == 1) ? gold_c : fire_c);
            HAL_Draw_Line(tail_x, tail_y + dy, tip_x, tip_y + dy, c);
        }

        const int dir_x = harpoon_from_left_ ? -1 : 1;
        HAL_Draw_Line(tip_x, tip_y, tip_x + dir_x * 9, tip_y - 2, core_c);
        HAL_Draw_Line(tip_x, tip_y, tip_x + dir_x * 7, tip_y + 6, gold_c);
        DrawSoftGlowOval(tip_x, tip_y, 12, 8, COL_HARPOON_FIRE, (uint8_t)(trail_fade * 145.0f));

        if (harpoon_impact_done_ && trail_fade > 0.12f)
        {
            const int shock_len = (int)LerpF(50.0f, 204.0f, 1.0f - trail_fade);
            DrawHorizontalBeam((int)cx, (int)cy, shock_len, 4, COL_HARPOON_FIRE, (uint8_t)(trail_fade * 150.0f));
            DrawHorizontalBeam((int)cx, (int)cy, (shock_len * 84) / 100, 2, COL_CORE_WHITE, (uint8_t)(trail_fade * 215.0f));
        }
    }

    for (int i = 0; i < SPARK_COUNT; ++i)
    {
        const Spark &s = sparks_[i];
        if (s.life <= 0.0f)
            continue;
        const float f = ClampF(s.life / s.max_life, 0.0f, 1.0f);
        HAL_Draw_Line((int)(s.x - s.vx * 0.028f), (int)(s.y - s.vy * 0.028f),
                      (int)s.x, (int)s.y, Blend565(COL_HARPOON_FIRE, COL_CORE_WHITE, f));
    }
}

void UIWhaleHeart::drawForegroundFrame(float e, float pulse, float px) const
{
    const float fg_shift = -px * 1.25f;
    const uint16_t rim = Blend565(COL_FG_RIM_DARK, COL_FG_RIM_BRIGHT, ClampF(e * 0.82f + pulse * 0.18f, 0.0f, 1.0f));
    const uint16_t mid_rim = Blend565U8(COL_FG_MID, rim, 108);
    const uint16_t bank_lit = Blend565(COL_FG_BANK_DARK, COL_FG_BANK_BRIGHT, e * 0.78f);

    // 1. 底部左右毛茸珊瑚礁丘（用快速渐变混合块 + 少量星点肌理，替代数千次单像素写入）
    const int sft_bank = (int)(fg_shift * 0.35f);
    for (int y = height_ - 32; y < height_; ++y)
    {
        const float u = (float)(y - (height_ - 32)) / 32.0f;
        const int mound_w = (int)LerpF(24.0f, 76.0f, SmoothStep(0.0f, 1.0f, u));
        const uint16_t bc = Blend565(COL_FG_MID, bank_lit, 0.25f + (1.0f - u) * 0.45f);
        const int l_end = mound_w + sft_bank;
        const int r_start = width_ - mound_w + sft_bank;
        if (l_end > 0)
            HAL_Blend_Rect(0, y, l_end, 1, bc, 168);
        if (r_start < width_)
            HAL_Blend_Rect(r_start, y, width_ - r_start, 1, bc, 168);
    }

    // 2. 逐行批量推送的前景巨型暗影拱柱（每行左右各一次 HAL_Sprite_PushImage）
    uint16_t span[96];
    const int sft_col = (int)(fg_shift * 0.45f);
    for (int y = 0; y < height_; ++y)
    {
        const float t = (float)y / (float)height_;
        const float top_u = ClampF(1.0f - t * 2.1f, 0.0f, 1.0f);
        const float bot_u = ClampF((t - 0.72f) / 0.28f, 0.0f, 1.0f);
        const float top_arch = top_u * top_u * 44.0f;
        const float bot_root = bot_u * bot_u * 24.0f;
        const int y_idx = (y * 255) / height_;
        const int wobble_l = (FastSin8(y_idx * 2) * 2) >> 7;
        const int wobble_r = (FastCos8(y_idx * 2) * 2) >> 7;

        const int left_w = ClampI((int)(19.0f + top_arch + bot_root) + wobble_l + sft_col, 0, 95);
        const int right_w = ClampI((int)(19.0f + top_arch + bot_root) + wobble_r - sft_col, 0, 95);

        if (left_w > 0)
        {
            for (int x = 0; x < left_w; ++x)
            {
                const int d = left_w - 1 - x;
                if (d == 0)
                    span[x] = rim;
                else if (d <= 2)
                    span[x] = mid_rim;
                else if (d <= 7)
                    span[x] = ((Hash2D(x, y) & 3U) == 0) ? COL_FG_DEEP : COL_FG_MID;
                else
                    span[x] = COL_FG_DEEP;
            }
            HAL_Sprite_PushImage(0, y, left_w, 1, span);
        }

        if (right_w > 0)
        {
            const int rx = width_ - right_w;
            for (int i = 0; i < right_w; ++i)
            {
                if (i == 0)
                    span[i] = rim;
                else if (i <= 2)
                    span[i] = mid_rim;
                else if (i <= 7)
                    span[i] = ((Hash2D(rx + i, y) & 3U) == 0) ? COL_FG_DEEP : COL_FG_MID;
                else
                    span[i] = COL_FG_DEEP;
            }
            HAL_Sprite_PushImage(rx, y, right_w, 1, span);
        }
    }

    // 3. 精细多级分叉冷灰蓝毛细静脉
    DrawCapillaryVein(13 + sft_col, 6, 9 + sft_col, height_ - 10, 4.2f, COL_FG_VEIN_BLUE, COL_FG_VEIN_DIM, 2);
    DrawCapillaryVein(34 + sft_col, 2, 16 + sft_col, 42, -3.2f, COL_FG_VEIN_BLUE, COL_FG_VEIN_DIM, 2);
    DrawCapillaryVein(width_ - 13 + sft_col, 6, width_ - 9 + sft_col, height_ - 10, -4.2f, COL_FG_VEIN_BLUE, COL_FG_VEIN_DIM, 2);
    DrawCapillaryVein(width_ - 34 + sft_col, 2, width_ - 16 + sft_col, 42, 3.2f, COL_FG_VEIN_BLUE, COL_FG_VEIN_DIM, 2);
}

void UIWhaleHeart::draw() const
{
    if (width_ <= 0 || height_ <= 0)
        return;

    const float total_energy = ClampF(energy_ + surge_energy_, 0.0f, 1.0f);
    const float pulse = beat_pulse_;
    const float px = parallax_px_;

    drawVaultBackdrop(total_energy, pulse, px);
    drawFloor(total_energy, pulse, px);
    drawOuterArches(total_energy, pulse, px);
    drawInnerArchPillars(total_energy, pulse, px);
    drawCoralSprouts(total_energy, px);
    drawHeartAssembly(total_energy, pulse, px);
    drawCoreGlowAndBeams(total_energy, pulse, px);
    drawLanterns(total_energy, pulse, px);
    drawEmbers(total_energy, pulse, px);
    drawHarpoonAndSparks(px);
    drawForegroundFrame(total_energy, pulse, px);
}
