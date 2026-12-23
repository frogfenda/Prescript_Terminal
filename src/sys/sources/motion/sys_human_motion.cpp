/*
【实现说明】本文件只负责编排现有三个数学模块，不新增第二套传感器采样或姿态积分器。每笔新IMU
先推进六轴Body→Human追踪并保存带时间戳的姿态历史，再尝试时间对齐最新地磁，最后只绕Human Z
限速修正航向。磁质量门失败时保留最后修正，基础六轴姿态与线性加速度仍继续更新。
*/
#include "sys/motion/sys_human_motion.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <new>

#include "sys/motion/sys_mag.h"
#include "sys/motion/sys_motion.h"

namespace SysHumanMotion
{
    namespace
    {
        constexpr float DEG_TO_RAD_F = 0.0174532925f;

        // 仅在双蛇杖/漂移调试显式请求对齐时才启用人体姿态追踪，把约 2.7 KiB 状态惰性放进 PSRAM。
        struct RuntimeState
        {
            SysHumanFrame::Tracker base_tracker;
            SysMagHeading::Constraint heading_constraint;
            SysMagAidedOrientation::Tracker magnetic_tracker;
            Snapshot snapshot;
            uint32_t last_motion_sequence = 0;
        };

        RuntimeState *s_state = nullptr;
        bool s_started = false;

        RuntimeState *EnsureState()
        {
            if (s_state)
                return s_state;
            void *mem = heap_caps_malloc_prefer(
                sizeof(RuntimeState), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
            if (!mem)
                return nullptr;
            s_state = new (mem) RuntimeState();
            return s_state;
        }

        float VectorMagnitude(float x, float y, float z)
        {
            return sqrtf(fmaxf(0.0f, x * x + y * y + z * z));
        }

        /**
         * 基础追踪器已经完成Body→Human旋转和去重力。磁辅助姿态是在其左侧再乘Rz(correction)，
         * 因而线性加速度只需执行完全相同的Human Z二维旋转；Z分量和重力扣除结果保持不变。
         */
        SysHumanFrame::Vector3 ApplyMagneticYaw(
            const SysHumanFrame::Vector3 &base_linear_accel,
            float correction_deg)
        {
            const float wrapped_deg = fmodf(correction_deg, 360.0f);
            const float angle = wrapped_deg * DEG_TO_RAD_F;
            const float cosine = cosf(angle);
            const float sine = sinf(angle);
            return {
                cosine * base_linear_accel.x - sine * base_linear_accel.y,
                sine * base_linear_accel.x + cosine * base_linear_accel.y,
                base_linear_accel.z,
            };
        }

        /**
         * 用“机身坐标→入口人体坐标”四元数执行q*v*q^-1。这里专门服务角速度坐标变换，不做
         * 积分、滤波或地磁采样；调用前必须先扣除入口静止校准得到的三轴陀螺零偏。
         */
        SysHumanFrame::Vector3 RotateBodyToHuman(
            const SysPose::Quaternion &rotation,
            const SysHumanFrame::Vector3 &value)
        {
            const float tx = 2.0f * (rotation.y * value.z - rotation.z * value.y);
            const float ty = 2.0f * (rotation.z * value.x - rotation.x * value.z);
            const float tz = 2.0f * (rotation.x * value.y - rotation.y * value.x);
            return {
                value.x + rotation.w * tx + rotation.y * tz - rotation.z * ty,
                value.y + rotation.w * ty + rotation.z * tx - rotation.x * tz,
                value.z + rotation.w * tz + rotation.x * ty - rotation.y * tx,
            };
        }

        void ResetOwnedState(bool alignment_active)
        {
            if (!alignment_active && !s_state)
                return;
            RuntimeState *state = EnsureState();
            if (!state)
                return;
            state->base_tracker.Begin();
            state->heading_constraint.Begin();
            state->magnetic_tracker.Begin();
            state->snapshot = {};
            state->snapshot.alignment_active = alignment_active;
            state->snapshot.base = state->base_tracker.GetSnapshot();
            state->snapshot.magnetic_heading = state->heading_constraint.GetSnapshot();
            state->snapshot.magnetic_orientation = state->magnetic_tracker.GetSnapshot();
            state->last_motion_sequence = 0;
        }
    }

    void Init()
    {
        ResetOwnedState(false);
        s_started = true;
    }

    void BeginAlignment()
    {
        if (!s_started)
            Init();
        ResetOwnedState(true);
        Serial.println("[人体姿态] 开始入口对齐：请保持屏幕朝上、底边朝向使用者并静止约1秒。");
    }

    bool Update()
    {
        if (!s_started || !s_state || !s_state->snapshot.alignment_active)
            return false;

        RuntimeState &state = *s_state;
        SysMotionSample motion = {};
        if (!SysMotion_GetLatest(&motion) || motion.sequence == state.last_motion_sequence)
            return false;
        state.last_motion_sequence = motion.sequence;
        state.snapshot.motion_sequence = motion.sequence;
        state.snapshot.motion_timestamp_us = motion.timestamp_us;
        /* 每个新序号先撤销逐帧有效性，只有本序号真的完成姿态更新后才重新发布，防止消费者
         * 把上一帧向量误配给当前SysMotionSample。 */
        state.snapshot.absolute_linear_accel_valid = false;
        state.snapshot.absolute_linear_accel_fresh = false;
        state.snapshot.angular_velocity_valid = false;

        SysHumanFrame::InputSample input = {};
        input.sequence = motion.sequence;
        input.timestamp_us = motion.timestamp_us;
        input.accel_fresh = motion.accel_fresh;
        input.gyro_fresh = motion.gyro_fresh;
        input.body_imu = motion.body_imu;
        const SysHumanFrame::Status previous_status = state.snapshot.base.status;
        const bool base_updated = state.base_tracker.Update(input);
        state.snapshot.base = state.base_tracker.GetSnapshot();

        if (previous_status != SysHumanFrame::Status::Tracking &&
            state.snapshot.base.status == SysHumanFrame::Status::Tracking)
        {
            /* 每轮入口只输出一次，既能确认严格静止门已经通过，也能从三轴数值快速识别是否仍把
             * 摆放动作误当零偏；这是可长期保留的状态转换日志，不在正常采样循环持续刷屏。 */
            Serial.printf("[人体姿态] 入口对齐完成：陀螺零偏=[%+.3f,%+.3f,%+.3f]dps。\n",
                          state.snapshot.base.gyro_bias_dps.x,
                          state.snapshot.base.gyro_bias_dps.y,
                          state.snapshot.base.gyro_bias_dps.z);
        }

        if (state.snapshot.base.status != SysHumanFrame::Status::Tracking)
        {
            return true;
        }

        /* Tracker只有在fresh陀螺帧上才推进姿态。若本序号只刷新了其他通道，不能拿上一帧四元数
         * 冒充当前时间姿态，也不能让磁纠偏按不存在的姿态时间步前进；保留上一笔正式输出即可。 */
        if (!base_updated)
        {
            return true;
        }
        state.heading_constraint.PushOrientation(motion.timestamp_us,
                                                 state.snapshot.base.aided_orientation);

        SysMagSample magnetic_sample = {};
        if (SysMag_GetLatest(&magnetic_sample))
        {
            /* micros()代表当前主循环年龄基准；地磁通常在同轮IMU之后采样，约束模块会等待下一帧
             * IMU补齐插值右边界，不会把正常的未来数百微秒误判为过期。 */
            state.heading_constraint.Update(micros(),
                                            state.snapshot.base.aided_orientation,
                                            magnetic_sample);
        }
        state.snapshot.magnetic_heading = state.heading_constraint.GetSnapshot();

        const float corrected_gx = motion.body_imu.gxDps - state.snapshot.base.gyro_bias_dps.x;
        const float corrected_gy = motion.body_imu.gyDps - state.snapshot.base.gyro_bias_dps.y;
        const float corrected_gz = motion.body_imu.gzDps - state.snapshot.base.gyro_bias_dps.z;
        const float gyro_magnitude_dps = VectorMagnitude(corrected_gx,
                                                         corrected_gy,
                                                         corrected_gz);
        const float accel_magnitude_g = VectorMagnitude(motion.body_imu.axG,
                                                        motion.body_imu.ayG,
                                                        motion.body_imu.azG);
        const float accel_delta_g = fabsf(accel_magnitude_g - 1.0f);
        state.magnetic_tracker.Update(motion.timestamp_us,
                                      state.snapshot.base.aided_orientation,
                                      gyro_magnitude_dps,
                                      accel_delta_g,
                                      state.snapshot.magnetic_heading);
        state.snapshot.magnetic_orientation = state.magnetic_tracker.GetSnapshot();

        if (state.snapshot.magnetic_orientation.orientation_valid)
        {
            const SysHumanFrame::Vector3 corrected_gyro_body = {
                corrected_gx,
                corrected_gy,
                corrected_gz,
            };
            state.snapshot.angular_velocity_human_dps = RotateBodyToHuman(
                state.snapshot.magnetic_orientation.orientation,
                corrected_gyro_body);
            state.snapshot.angular_velocity_valid = motion.gyro_fresh;

            state.snapshot.absolute_linear_accel_human_g = ApplyMagneticYaw(
                state.snapshot.base.linear_accel_human_g,
                state.snapshot.magnetic_orientation.correction_deg);
            state.snapshot.absolute_linear_accel_valid = true;
            state.snapshot.absolute_linear_accel_fresh = motion.accel_fresh;
        }
        else
        {
            state.snapshot.absolute_linear_accel_valid = false;
            state.snapshot.angular_velocity_valid = false;
        }
        return true;
    }

    bool GetSnapshot(Snapshot *out)
    {
        if (!out || !s_started)
            return false;
        *out = s_state ? s_state->snapshot : Snapshot{};
        return true;
    }
}
