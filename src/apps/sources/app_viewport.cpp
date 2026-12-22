/*
【模块职责】“观测窗”二级菜单及新增沉浸式动态场景页面（白鲸心脏、呼啸山庄）。
【分层边界】
- AppViewport 继承 AppMenuBase，只负责将“海 / 白鲸心脏 / 呼啸山庄 / 返回”路由到对应 AppId；
- AppWhaleHeart 与 AppWutheringHeights 共享统一的 SysMotion + MahonySolver 姿态解算与空闲计时逻辑，
  不直接访问 BSP/I2C，不绘制底层像素；全部图形模拟与绘制归 UIWhaleHeart / UIWutheringHeights。
【交互与反馈约定】
- 暂不叠加故障解码字幕层；
- 旋钮调节场景强度（白鲸心脏：暗红幽深 ↔ 白炽圣殿；呼啸山庄：细雨追忆 ↔ 雷暴高潮），无震动干扰；
- 短按触发各场景主特效（白鲸心脏：燃气捕鲸叉突刺；呼啸山庄：分叉雷电），且仅主特效触发线性马达触觉；
- 双击提供便捷交互（白鲸心脏：暗红/白炽快速切换；呼啸山庄：呼啸阵风卷起紫花瓣），不触发震动；
- 长按返回观测窗二级菜单。
*/
#include "apps/app_menu_base.h"

#include <math.h>
#include <memory>
#include <new>

#include "hal/hal.h"
#include "lang/ui_strings.h"
#include "sys/app_manager.h"
#include "sys/motion/sys_motion.h"
#include "sys/motion/sys_pose_solver.h"
#include "sys/sys_feedback.h"
#include "sys/sys_haptic.h"
#include "ui/ui_clock.h"
#include "ui/ui_theme.h"
#include "ui/ui_whale_heart.h"
#include "ui/ui_wuthering_heights.h"

namespace
{
    constexpr float DEFAULT_IMU_SAMPLE_HZ = 120.0f;
    constexpr uint32_t MOTION_STALE_MS = 160;
    constexpr uint32_t MOTION_DISCONTINUITY_US = 100000;
    constexpr float IDLE_ROLL_DELTA_DEG = 0.8f;
    constexpr float IDLE_ROLL_RATE_DPS = 14.0f;
    constexpr float IDLE_LINEAR_ACCEL_G = 0.075f;
    constexpr float LINEAR_ACCEL_DEAD_ZONE_G = 0.025f;
    constexpr uint32_t IDLE_REFRESH_INTERVAL_MS = 350;
    constexpr float KNOB_INTENSITY_STEP = 0.08f;

    float ClampFloat(float value, float low, float high)
    {
        if (value < low)
            return low;
        if (value > high)
            return high;
        return value;
    }

    float ApplyDeadZone(float value, float dead_zone)
    {
        if (fabsf(value) <= dead_zone)
            return 0.0f;
        return value > 0.0f ? value - dead_zone : value + dead_zone;
    }

    /**
     * 与 AppSea 保持完全一致的机身→观测窗局部坐标转换（已在 V4.5 真机验证倾角方向）：
     * SceneX = +BodyY, SceneY = -BodyX, SceneZ = +BodyZ。
     */
    SysPose::ImuSample BodyToViewportFrame(const SysPose::ImuSample &body)
    {
        SysPose::ImuSample out = {};
        out.axG = body.ayG;
        out.ayG = -body.axG;
        out.azG = body.azG;
        out.gxDps = body.gyDps;
        out.gyDps = -body.gxDps;
        out.gzDps = body.gzDps;
        return out;
    }

    struct ViewportMotionState
    {
        float roll_deg = 0.0f;
        float roll_rate_dps = 0.0f;
        float lateral_accel_g = 0.0f;
        float vertical_accel_g = 0.0f;
        bool valid = false;
    };

    /**
     * 供观测窗动态场景共用的六轴姿态跟踪器。
     * 复用 SysMotion 最新采样与 MahonySolver，并在真实晃动/倾斜时限频刷新空闲计时，
     * 保证静置后依然遵循全局自动待机设置。
     */
    class ViewportMotionTracker
    {
    public:
        void reset()
        {
            SysMotionAcquisitionConfig cfg = {};
            imu_sample_hz_ = SysMotion_GetAcquisitionConfig(&cfg)
                                 ? (float)cfg.output_rate_hz
                                 : DEFAULT_IMU_SAMPLE_HZ;
            pose_solver_.Begin(imu_sample_hz_);
            last_motion_sequence_ = 0;
            last_motion_timestamp_us_ = 0;
            last_motion_received_ms_ = 0;
            last_idle_refresh_ms_ = 0;
            previous_activity_roll_deg_ = 0.0f;
            peak_lateral_accel_g_ = 0.0f;
            peak_vertical_accel_g_ = 0.0f;
            pose_valid_ = false;
            state_ = {};
        }

        void onResume()
        {
            last_motion_sequence_ = 0;
            peak_lateral_accel_g_ = 0.0f;
            peak_vertical_accel_g_ = 0.0f;
        }

        void onBackground()
        {
            state_.roll_rate_dps = 0.0f;
            state_.lateral_accel_g = 0.0f;
            state_.vertical_accel_g = 0.0f;
            state_.valid = false;
            peak_lateral_accel_g_ = 0.0f;
            peak_vertical_accel_g_ = 0.0f;
        }

        void update()
        {
            SysMotionSample sample = {};
            if (!SysMotion_GetLatest(&sample) || sample.sequence == last_motion_sequence_)
                return;

            last_motion_sequence_ = sample.sequence;
            if (!sample.gyro_fresh)
                return;

            const uint32_t prev_ts = last_motion_timestamp_us_;
            const bool discontinuity = prev_ts != 0 &&
                                       sample.timestamp_us - prev_ts > MOTION_DISCONTINUITY_US;
            if (discontinuity)
            {
                pose_solver_.Begin(imu_sample_hz_);
                pose_valid_ = false;
            }
            last_motion_timestamp_us_ = sample.timestamp_us;

            const SysPose::ImuSample imu = BodyToViewportFrame(sample.body_imu);
            pose_solver_.Update(imu);
            const SysPose::Result pose = pose_solver_.GetResult(false);
            if (!pose.valid)
                return;

            state_.roll_deg = pose.euler.rollDeg;
            state_.roll_rate_dps = imu.gxDps;

            if (sample.accel_fresh)
            {
                const SysPose::Quaternion &q = pose.quaternion;
                const float expected_gy = 2.0f * (q.w * q.x + q.y * q.z);
                const float expected_gz = q.w * q.w - q.x * q.x - q.y * q.y + q.z * q.z;
                state_.lateral_accel_g = ApplyDeadZone(imu.ayG - expected_gy, LINEAR_ACCEL_DEAD_ZONE_G);
                state_.vertical_accel_g = ApplyDeadZone(imu.azG - expected_gz, LINEAR_ACCEL_DEAD_ZONE_G);
                // 锁存两帧渲染间隔内的峰值线加速度，确保 30Hz 帧同步步进也不会漏掉快速甩动。
                if (fabsf(state_.lateral_accel_g) > fabsf(peak_lateral_accel_g_))
                    peak_lateral_accel_g_ = state_.lateral_accel_g;
                if (fabsf(state_.vertical_accel_g) > fabsf(peak_vertical_accel_g_))
                    peak_vertical_accel_g_ = state_.vertical_accel_g;
            }

            state_.valid = true;
            pose_valid_ = true;
            last_motion_received_ms_ = millis();

            const float roll_delta = fabsf(state_.roll_deg - previous_activity_roll_deg_);
            const float linear_activity = fabsf(state_.lateral_accel_g) + fabsf(state_.vertical_accel_g);
            const uint32_t now = millis();
            if ((roll_delta >= IDLE_ROLL_DELTA_DEG ||
                 fabsf(state_.roll_rate_dps) >= IDLE_ROLL_RATE_DPS ||
                 linear_activity >= IDLE_LINEAR_ACCEL_G) &&
                now - last_idle_refresh_ms_ >= IDLE_REFRESH_INTERVAL_MS)
            {
                appManager.resetIdleTimer();
                last_idle_refresh_ms_ = now;
                previous_activity_roll_deg_ = state_.roll_deg;
            }
        }

        ViewportMotionState consumeForFrame()
        {
            ViewportMotionState out = state_;
            out.valid = pose_valid_ && (millis() - last_motion_received_ms_ <= MOTION_STALE_MS);
            if (fabsf(peak_lateral_accel_g_) > fabsf(out.lateral_accel_g))
                out.lateral_accel_g = peak_lateral_accel_g_;
            if (fabsf(peak_vertical_accel_g_) > fabsf(out.vertical_accel_g))
                out.vertical_accel_g = peak_vertical_accel_g_;
            peak_lateral_accel_g_ = 0.0f;
            peak_vertical_accel_g_ = 0.0f;
            return out;
        }

        ViewportMotionState current() const
        {
            ViewportMotionState out = state_;
            out.valid = pose_valid_ && (millis() - last_motion_received_ms_ <= MOTION_STALE_MS);
            return out;
        }

    private:
        SysPose::MahonySolver pose_solver_;
        float imu_sample_hz_ = DEFAULT_IMU_SAMPLE_HZ;
        uint32_t last_motion_sequence_ = 0;
        uint32_t last_motion_timestamp_us_ = 0;
        uint32_t last_motion_received_ms_ = 0;
        uint32_t last_idle_refresh_ms_ = 0;
        float previous_activity_roll_deg_ = 0.0f;
        float peak_lateral_accel_g_ = 0.0f;
        float peak_vertical_accel_g_ = 0.0f;
        bool pose_valid_ = false;
        ViewportMotionState state_ = {};
    };
}

/**
 * 观测窗二级菜单：集中收纳“海 / 白鲸心脏 / 呼啸山庄 / 返回”。
 */
class AppViewport : public AppMenuBase
{
protected:
    int getMenuCount() override { return 4; }

    const char *getTitle() override
    {
        return UIStrings::ViewportMenuTitle(appManager.getLanguage());
    }

    const char *getItemText(int index) override
    {
        return UIStrings::ViewportMenuItem(appManager.getLanguage(), index);
    }

    void onItemClicked(int index) override
    {
        if (index == 0)
            appManager.push(AppId::Sea);
        else if (index == 1)
            appManager.push(AppId::WhaleHeart);
        else if (index == 2)
            appManager.push(AppId::WutheringHeights);
        else if (index == 3)
            appManager.popApp();
    }

    void onLongPressed() override { appManager.popApp(); }
};

/**
 * 观测窗子场景：第五章·白鲸心脏。
 * 旋钮调节暗红↔白炽能量，短按发射燃气捕鲸叉（命中瞬间触发震动），双击快速切换暗/亮两态，长按返回。
 */
class AppWhaleHeart : public AppBase
{
private:
    std::unique_ptr<UIWhaleHeart> scene_;
    ViewportMotionTracker motion_;
    float target_energy_ = 0.18f;
    uint32_t last_physics_ms_ = 0;
    uint32_t last_render_ms_ = 0;

    void drawFrame()
    {
        // UIWhaleHeart::draw() 逐行覆盖全部 428×142 像素，跳过冗余全屏清零节省 121KB 内存写。
        if (scene_)
            scene_->draw();
        else
            HAL_Sprite_Clear();
        HAL_Screen_Update();
    }

public:
    void onCreate() override
    {
        scene_.reset(new (std::nothrow) UIWhaleHeart());
        if (scene_)
            scene_->reset(HAL_Get_Screen_Width(), HAL_Get_Screen_Height(), (uint32_t)esp_random());
        motion_.reset();
        target_energy_ = 0.18f;
        last_physics_ms_ = millis();
        last_render_ms_ = 0;
        drawFrame();
    }

    void onResume() override
    {
        last_physics_ms_ = millis();
        last_render_ms_ = 0;
        motion_.onResume();
        drawFrame();
    }

    void onBackground() override
    {
        motion_.onBackground();
    }

    void onDestroy() override
    {
        scene_.reset();
    }

    void onLoop() override
    {
        if (!scene_)
            return;

        motion_.update();

        // 帧同步单次步进 + 渲染：既避免 60Hz/30Hz 拍频抖动，也省去多余的离帧模拟计算。
        if (!UIClock_Due(last_render_ms_, UITheme::FRAME_NORMAL_MS))
            return;

        const uint32_t now = millis();
        const float dt = (float)(now - last_physics_ms_) / 1000.0f;
        last_physics_ms_ = now;

        const ViewportMotionState m = motion_.consumeForFrame();
        UIWhaleHeartFrameInput frame = {};
        frame.motion.roll_deg = m.roll_deg;
        frame.motion.roll_rate_dps = m.roll_rate_dps;
        frame.motion.lateral_accel_g = m.lateral_accel_g;
        frame.motion.vertical_accel_g = m.vertical_accel_g;
        frame.motion.valid = m.valid;
        frame.target_energy = target_energy_;

        const UIWhaleHeartEvents ev = scene_->update(dt, frame);
        // 仅主特效（捕鲸叉命中瞬间）触发触觉震动；日常心跳搏动保持静默。
        if (ev.harpoon_impacted)
            sysHaptic.playAlert();

        drawFrame();
    }

    void onKnob(int delta) override
    {
        if (delta == 0)
            return;
        target_energy_ = ClampFloat(target_energy_ + (float)delta * KNOB_INTENSITY_STEP, 0.0f, 1.0f);
    }

    void onKeyShort() override
    {
        if (scene_)
            scene_->triggerHarpoonStrike();
    }

    void onKeyDouble() override
    {
        target_energy_ = (target_energy_ < 0.55f) ? 0.95f : 0.12f;
    }

    void onKeyLong() override
    {
        Feedback_PlayBack();
        appManager.popApp();
    }
};

/**
 * 观测窗子场景：第六章·呼啸山庄天台花田。
 * 旋钮调节风暴烈度，机身倾角控风向与视差，短按召唤分叉雷电（主特效震动），双击掀阵风卷瓣，长按返回。
 */
class AppWutheringHeights : public AppBase
{
private:
    std::unique_ptr<UIWutheringHeights> scene_;
    ViewportMotionTracker motion_;
    float target_storm_ = 0.42f;
    uint32_t last_physics_ms_ = 0;
    uint32_t last_render_ms_ = 0;

    void drawFrame()
    {
        // UIWutheringHeights::draw() 完整覆盖 428×142 全屏，跳过冗余全屏清零。
        if (scene_)
            scene_->draw();
        else
            HAL_Sprite_Clear();
        HAL_Screen_Update();
    }

public:
    void onCreate() override
    {
        scene_.reset(new (std::nothrow) UIWutheringHeights());
        if (scene_)
            scene_->reset(HAL_Get_Screen_Width(), HAL_Get_Screen_Height(), (uint32_t)esp_random());
        motion_.reset();
        target_storm_ = 0.42f;
        last_physics_ms_ = millis();
        last_render_ms_ = 0;
        drawFrame();
    }

    void onResume() override
    {
        last_physics_ms_ = millis();
        last_render_ms_ = 0;
        motion_.onResume();
        drawFrame();
    }

    void onBackground() override
    {
        motion_.onBackground();
    }

    void onDestroy() override
    {
        scene_.reset();
    }

    void onLoop() override
    {
        if (!scene_)
            return;

        motion_.update();

        if (!UIClock_Due(last_render_ms_, UITheme::FRAME_NORMAL_MS))
            return;

        const uint32_t now = millis();
        const float dt = (float)(now - last_physics_ms_) / 1000.0f;
        last_physics_ms_ = now;

        const ViewportMotionState m = motion_.consumeForFrame();
        UIWutheringFrameInput frame = {};
        frame.motion.roll_deg = m.roll_deg;
        frame.motion.lateral_accel_g = m.lateral_accel_g;
        frame.motion.valid = m.valid;
        frame.target_storm = target_storm_;

        const UIWutheringEvents ev = scene_->update(dt, frame);
        // 仅主特效（雷暴闪电劈落）触发触觉震动；日常细雨与阵风卷瓣保持静默。
        if (ev.lightning_triggered)
            sysHaptic.playConfirm();

        drawFrame();
    }

    void onKnob(int delta) override
    {
        if (delta == 0)
            return;
        target_storm_ = ClampFloat(target_storm_ + (float)delta * KNOB_INTENSITY_STEP, 0.0f, 1.0f);
    }

    void onKeyShort() override
    {
        if (!scene_)
            return;
        scene_->triggerLightning();
        sysHaptic.playConfirm();
    }

    void onKeyDouble() override
    {
        if (!scene_)
            return;
        const ViewportMotionState m = motion_.current();
        scene_->triggerWindGust(m.roll_deg >= 0.0f ? -1.0f : 1.0f);
    }

    void onKeyLong() override
    {
        Feedback_PlayBack();
        appManager.popApp();
    }
};

AppViewport instanceViewport;
AppBase *appViewport = &instanceViewport;

AppWhaleHeart instanceWhaleHeart;
AppBase *appWhaleHeart = &instanceWhaleHeart;

AppWutheringHeights instanceWutheringHeights;
AppBase *appWutheringHeights = &instanceWutheringHeights;
