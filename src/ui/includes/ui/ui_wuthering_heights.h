/*
【模块职责】提供适合 428×142 长条屏的“呼啸山庄天台花田”程序化场景渲染与风雨物理状态机。
【视觉特色】以低饱和黑灰冷褐暴雨夜衬托近三百簇“星星点点闪烁的紫红石楠花”、透视石栏杆（栏柱缝隙
透见花田）、残破哥特砖石尖塔、远景 T 巢工业烟囱与迷雾尖崖、斜向多层雨丝、漫天旋舞花瓣及分叉雷电。
【能力边界】本模块只消费上层解算的倾角、横向加速度、风暴目标值与手动引雷指令，不访问 IMU、音频、
震动或 App 生命周期；不绘制字幕层，调用方可在 draw() 后叠放叙事层并统一推屏。
【资源约束】全部花簇、草叶、花瓣与雨滴保存在紧凑固定容量成员中，零动态内存分配，不申请第二块全屏缓冲。
*/
#pragma once

#include <Arduino.h>

/** 单帧运动输入：倾角控制呼啸风向与 2.5D 视差，横向甩动激起席卷花海的狂风阵风。 */
struct UIWutheringMotionInput
{
    float roll_deg = 0.0f;        // 左右倾角，单位：度。
    float lateral_accel_g = 0.0f; // 去重力后的横向线性加速度，单位：g。
    bool valid = false;
};

/** 单帧天气与风暴目标输入：storm_intensity 0(细雨追忆) ~ 1(雷暴高潮)。 */
struct UIWutheringFrameInput
{
    UIWutheringMotionInput motion;
    float target_storm = 0.45f;
};

/** 本帧语义事件，供上层可选绑定雷声/雨风音效与线性马达触觉。 */
struct UIWutheringEvents
{
    bool lightning_triggered = false; // 主闪光触发瞬间。
    bool gust_triggered = false;      // 狂风骤起（卷起大批花瓣）。
    float current_storm = 0.0f;       // 当前平滑后的风暴烈度 0~1。
    float wind_strength = 0.0f;       // 当前综合风力（含方向，-1~+1）。
};

class UIWutheringHeights
{
public:
    /** 按画布尺寸重置石楠花田分布、哥特细节随机种子、花瓣与雨丝池。 */
    void reset(int width, int height, uint32_t seed = 0x6E47B091UL);

    /** 推进一次风雨、花海闪烁波浪、花瓣漂移与闪电状态机；建议 30~60Hz 调用。 */
    UIWutheringEvents update(float dt_seconds, const UIWutheringFrameInput &input);

    /** 手动触发一次撕裂夜空的分叉闪电（伴随短暂二次余闪与照亮花田效果）。 */
    void triggerLightning();

    /** 手动或由晃动触发一阵呼啸强风，从花田卷起成片紫红花瓣掠过前景。 */
    void triggerWindGust(float direction_sign = -1.0f);

    /**
     * 按“暴雨云与远景闪电→T巢烟囱剪影→荒原尖崖与迷雾→锻铁尖刺围栏→暗绿草场与星点闪烁紫红石楠花海→
     * 前景斜向石质葫芦栏杆与湿润地砖→残破哥特砖石尖塔→中/前景翻飞紫红花瓣与斜向暴雨”顺序绘制。
     * 不清空 Sprite、不推屏，由调用方统一 HAL_Screen_Update()。
     */
    void draw() const;

private:
    static constexpr int FLOWER_COUNT = 640;
    static constexpr int GRASS_COUNT = 180;
    static constexpr int PETAL_COUNT = 48;
    static constexpr int RAIN_COUNT = 60;
    static constexpr int BOUGH_MOTE_COUNT = 16;
    static constexpr int SKYLINE_BARS = 56;
    static constexpr int CRAG_COUNT = 8;

    /** 单簇石楠花：紧凑 9 字节存储，支持 620 簇星点紫花独立闪烁与随风起伏。 */
    struct HeatherFlower
    {
        int16_t x = 0;       // 基准横坐标（已按透视花带分布）
        int16_t y = 0;       // 基准纵坐标
        uint8_t depth = 0;   // 0=远花海(极细微), 1=中景, 2=近栏杆前缘
        uint8_t hue = 0;     // 0=深梅紫, 1=亮洋红, 2=粉紫星点, 3=冷薰衣草高光
        uint8_t phase = 0;   // 独立闪烁初相 (0~255)
        uint8_t speed = 1;   // 独立闪烁频率档位
        uint8_t size = 1;    // 1=单像素星点, 2=双像素花穗, 3=微簇花朵
    };

    struct GrassTuft
    {
        int16_t x = 0;
        int16_t y = 0;
        uint8_t h = 4;
        uint8_t tone = 0;
    };

    struct Petal
    {
        float x = 0.0f;
        float y = 0.0f;
        float vx = 0.0f;
        float vy = 0.0f;
        float phase = 0.0f;
        float spin = 3.0f;
        uint8_t depth = 1; // 0=中景细瓣, 1=前景主花瓣, 2=贴镜大花瓣
        uint8_t hue = 0;
    };

    struct RainDrop
    {
        float x = 0.0f;
        float y = 0.0f;
        float speed = 160.0f;
        uint8_t length = 10;
        uint8_t layer = 0; // 0=远雾雨, 1=中景雨, 2=前景锐利雨丝
    };

    struct SkylineBuilding
    {
        int16_t x = 0;
        uint8_t w = 6;
        uint8_t h = 10;
        uint8_t chimney_h = 0;
        uint8_t chimney_off = 0;
    };

    struct CragPeak
    {
        int16_t x = 0;
        uint8_t half_w = 10;
        uint8_t h = 24;
        uint8_t mist_w = 16;
    };

    struct BoughMote
    {
        float x = 0.0f;
        float y = 0.0f;
        float vx = 0.0f;
        float vy = 0.0f;
        float phase = 0.0f;
        float life = 0.0f;
        float max_life = 1.0f;
    };

    int width_ = 0;
    int height_ = 0;
    uint32_t rng_state_ = 0x6E47B091UL;

    float time_seconds_ = 0.0f;
    float storm_ = 0.45f;
    float filtered_roll_deg_ = 0.0f;
    float parallax_px_ = 0.0f;
    float wind_x_ = -0.35f;   // 综合风场 (-1.5 ~ +1.5)，负值向左吹、正值向右吹
    float gust_energy_ = 0.0f;
    float gust_dir_ = -1.0f;

    // 闪电状态机（含偶发二次余闪）
    float lightning_flash_ = 0.0f;
    float next_lightning_in_ = 3.2f;
    uint8_t lightning_stage_ = 0;
    float lightning_stage_timer_ = 0.0f;
    int16_t lightning_x_ = 110;
    uint32_t lightning_seed_ = 1;

    HeatherFlower flowers_[FLOWER_COUNT] = {};
    GrassTuft grasses_[GRASS_COUNT] = {};
    Petal petals_[PETAL_COUNT] = {};
    RainDrop rains_[RAIN_COUNT] = {};
    BoughMote bough_motes_[BOUGH_MOTE_COUNT] = {};
    SkylineBuilding skyline_[SKYLINE_BARS] = {};
    CragPeak crags_[CRAG_COUNT] = {};

    uint32_t nextRand();
    float nextRandUnit();
    void initStaticScenery();
    void respawnPetal(int idx, bool random_pos, bool from_meadow);
    void respawnRain(int idx, bool random_y);
    void respawnBoughMote(int idx, bool random_life);

    // 高位露台石栏杆上沿斜线 Y 坐标（俯视透视：左下贴近镜头、向右上方陡斜收敛）。
    int balustradeTopY(int x, float px) const;
    // 远景铁围栏上沿 Y 坐标（位于低洼花田外缘，呈折角俯视透视）。
    int ironFenceTopY(int x, float px) const;

    void drawStormSkyAndLightning(float flash, float px) const;
    void drawIndustrialSkylineAndCrags(float flash, float px) const;
    void drawIronFence(float flash, float px) const;
    void drawMeadowAndTwinklingFlowers(float flash, float px) const;
    void drawTerraceAndBalustrade(float flash, float px) const;
    void drawGothicTower(float flash, float px) const;
    void drawGoldenBough(float flash, float px) const;
    void drawPetals(uint8_t min_depth, uint8_t max_depth, float flash, float px) const;
    void drawRain(uint8_t layer_mask, float flash) const;
};
