/*
【模块职责】提供适合 428×142 长条屏的高精细像素风“白鲸心脏”程序化场景渲染与物理状态机。
【视觉特色】采用与呼啸山庄同级的逐像素肌理与光影工艺，在“暗红幽深态（图2）”与“白炽圣殿态（图1）”
之间连续演变：
  - 远景骨肋镂空回廊与嵌入式蜂窝脉络透光天窗
  - 透视血肉大理石地面、柱脚珊瑚骨芽与心核/提灯暖光倒影
  - 逐像素圆柱受光、柱根多孔镂空与内敛脉络波动的哥特肉膜拱柱
  - 立体编织纤维心囊、上展肌腱冠、下锚双韧带与双峰搏动（Lub-Dub）的炽白心核
  - 精细铁艺格栅鲸油提灯（物理摆锤）与 70 颗独立闪烁升腾的暖金光尘
  - 精细分叉冷灰蓝静脉前景暗影拱框与燃气捕鲸叉冲击演出
【资源约束】全部状态保存在紧凑固定容量成员中，零动态内存分配，仅复用 HAL 原语，不申请第二块全屏缓冲。
*/
#pragma once

#include <Arduino.h>

/** 单帧运动输入：倾角驱动 2.5D 拱廊景深视差与鲸油提灯物理摆锤，加速度激起微弱共鸣。 */
struct UIWhaleHeartMotionInput
{
    float roll_deg = 0.0f;         // 左右倾角，单位：度。
    float roll_rate_dps = 0.0f;    // 绕机身水平轴角速度，单位：度/秒。
    float lateral_accel_g = 0.0f;  // 横向线性加速度，单位：g。
    float vertical_accel_g = 0.0f; // 纵向线性加速度，单位：g。
    bool valid = false;
};

/** 单帧业务输入：target_energy 控制“暗红幽深态(0) ↔ 白炽圣殿态(1)”的连续演变。 */
struct UIWhaleHeartFrameInput
{
    UIWhaleHeartMotionInput motion;
    float target_energy = 0.25f;
};

/** 本帧语义事件，供上层可选联动触觉心跳震动与音效，UI 层本身不直接发声/震动。 */
struct UIWhaleHeartEvents
{
    bool lub_triggered = false;    // 主搏动触发。
    bool dub_triggered = false;    // 次搏动触发。
    bool harpoon_impacted = false; // 捕鲸叉命中瞬间。
    float current_energy = 0.0f;   // 当前平滑能量（0~1）。
    float current_bpm = 58.0f;     // 当前心率（BPM）。
};

class UIWhaleHeart
{
public:
    /** 按画布尺寸重置心跳相位、提灯摆锤、70 颗闪烁光尘与冲击状态；非法尺寸下安全空操作。 */
    void reset(int width, int height, uint32_t seed = 0x5A17C0DEUL);

    /** 推进一次物理与动画状态；建议 30~60Hz 调用，返回本帧搏动/命中语义事件。 */
    UIWhaleHeartEvents update(float dt_seconds, const UIWhaleHeartFrameInput &input);

    /** 触发一次“燃气捕鲸叉刺穿心核”交互演出。 */
    void triggerHarpoonStrike();

    /** 绘制整帧白鲸心脏场景到 HAL Sprite（不清空、不推屏，由调用方统一 HAL_Screen_Update）。 */
    void draw() const;

private:
    static constexpr int EMBER_COUNT = 70;
    static constexpr int SPARK_COUNT = 26;
    static constexpr int LANTERN_COUNT = 4;
    static constexpr int FLOOR_ROWS = 38;
    static constexpr int FLOOR_COLS = 232; // 2px 横向步进，覆盖 428px + 左右视差余量
    static constexpr int SKYLIGHT_H = 23;
    static constexpr int SKYLIGHT_W = 72;

    struct Ember
    {
        float x = 0.0f;
        float y = 0.0f;
        float vx = 0.0f;
        float vy = 0.0f;
        float phase = 0.0f;
        uint8_t speed = 3;
        uint8_t depth = 0; // 0=远景暗金, 1=中景暖金, 2=前景星芒白金
    };

    struct Spark
    {
        float x = 0.0f;
        float y = 0.0f;
        float vx = 0.0f;
        float vy = 0.0f;
        float life = 0.0f;
        float max_life = 0.5f;
    };

    struct LanternPendulum
    {
        float angle_rad = 0.0f;
        float angular_vel = 0.0f;
        float length_scale = 1.0f;
        float phase_offset = 0.0f;
    };

    int width_ = 0;
    int height_ = 0;
    uint32_t rng_state_ = 0x5A17C0DEUL;

    float time_seconds_ = 0.0f;
    float energy_ = 0.25f;
    float surge_energy_ = 0.0f;

    float filtered_roll_deg_ = 0.0f;
    float filtered_lateral_g_ = 0.0f;
    float parallax_px_ = 0.0f;

    float beat_phase_ = 0.0f;
    float beat_pulse_ = 0.0f;
    float vein_wave_ = 0.0f;
    float heart_tremor_ = 0.0f;
    bool lub_fired_in_cycle_ = false;
    bool dub_fired_in_cycle_ = false;

    bool harpoon_active_ = false;
    bool harpoon_impact_done_ = false;
    float harpoon_time_ = 0.0f;
    float impact_flash_ = 0.0f;
    int harpoon_from_left_ = 1;

    Ember embers_[EMBER_COUNT] = {};
    Spark sparks_[SPARK_COUNT] = {};
    LanternPendulum lanterns_[LANTERN_COUNT] = {};

    // reset() 时一次性预计算的静态纹理场（按需在堆上分配的 UIWhaleHeart 实例内，零常驻静态 DRAM 占用）。
    uint8_t floor_web_[FLOOR_ROWS][FLOOR_COLS] = {};      // 0..255：地面大理石筋膜权重
    uint8_t skylight_map_[2][SKYLIGHT_H][SKYLIGHT_W] = {}; // 0=外部, 1=叶脉网, 2..15=透光辉度档位
    uint8_t bone_lace_map_[100][42] = {};                 // 远景骨肋回廊孔隙掩码（0=镂空, 1=柔肋, 2=主肋）

    uint32_t nextRand();
    float nextRandUnit();
    void initStaticMaps();
    void respawnEmber(int index, bool random_y);
    void spawnImpactSparks(float cx, float cy);

    void drawVaultBackdrop(float e, float pulse, float px) const;
    void drawFloor(float e, float pulse, float px) const;
    void drawOuterArches(float e, float pulse, float px) const;
    void drawInnerArchPillars(float e, float pulse, float px) const;
    void drawCoralSprouts(float e, float px) const;
    void drawHeartAssembly(float e, float pulse, float px) const;
    void drawCoreGlowAndBeams(float e, float pulse, float px) const;
    void drawLanterns(float e, float pulse, float px) const;
    void drawEmbers(float e, float pulse, float px) const;
    void drawHarpoonAndSparks(float px) const;
    void drawForegroundFrame(float e, float pulse, float px) const;
};
