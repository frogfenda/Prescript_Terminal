#include <Arduino.h>
#include <WiFi.h>
#include "sys/sys_config.h"
#include "sys/sys_device_identity.h"
#include "sys/sys_device_binding.h"
#include "net/net_service.h"
#include "sys/sys_time.h"
#include "sys/sys_calendar.h"
#include "sys/sys_mailbox.h"
#include "sys/sys_auto_push.h"
#include "sys/sys_ble.h"
#include "sys/storage/sys_fs.h"
#include "sys/resources/sys_ordinary_prescripts.h"
#include "hal/hal.h"
#include "sys/app_manager.h"
#include "sys/sys_audio.h"
#include "sys/sys_haptic.h"
#include "sys/sys_nfc.h"
#include "sys/sys_power.h"
#include "sys/sys_constants.h"
#include "sys/sys_prescript_target.h"
#include "sys/sys_command_registry.h"
#include "sys/motion/sys_motion.h"
#include "sys/motion/sys_mag.h"
#include "sys/motion/sys_human_motion.h"
#include "sys/motion/sys_gesture.h"
#include "sys/storage/sys_usb_mode.h"
#include "sys/storage/sys_usb_session.h"
#include "sys/storage/sys_fat_update.h"
#include "sys/resources/sys_res.h"
#include "bsp/bsp_board.h"
#include "ui/ui_boot.h"

void setup()
{
    BSP::Board::BeginEarly();
    setCpuFrequencyMhz(PrescriptConst::CPU_RUNTIME_MHZ);

    SysUsbSession::BeginAndHandleBootMode();

    HAL_Init();
    UIBoot::Begin();
    // Complete motion before filesystem/BT initialization can stall the cache.
    // Its final emblem stays visible while the remaining services prepare.
    UIBoot::Finish();

    Serial.println("[系统] 正在启动。");

    /*
     * 开机先显式关闭 WiFi。
     * 网络服务后续会通过 NetService_RequestBootSync() 延迟触发自动同步，
     * 避免 setup 阶段立刻拉起 WiFi 扫描导致首屏和菜单动画变慢。
     */
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);

    /*
     * 独立板级外设在文件系统和APP之前完成只读探测。外挂SPI NOR仅注册分区，不擦除或格式化，
     * 探测失败不会影响内部Flash上的LittleFS启动；外挂FAT会在后续统一挂载时独立报告失败。
     */
    BSP::Board::Begin();

    SysFatUpdate::PrepareApplicationFilesystemsAtBoot();
    sysConfig.load();
    // 身份凭据使用独立 NVS 分区，不依赖 LittleFS 配置是否可读，也不在这里触发任何联网行为。
    SysDeviceIdentity_Init();

    /*
     * 先把配置中的语言写入 AppManager。
     * 这样FAT普通指令和后续SysRes_Init都能按正确语言加载资源。
     */
    appManager.loadLanguageFromConfig();
    SysOrdinaryPrescripts::Load();

    /*
     * SysTime_Init 设置时区并从板载 RTC 恢复时间；RTC 不可信时等待网络或手动校时。
     * 该过程只访问本地 I2C，不联网。
     * 网络对时由 NetService_Init + NetService_RequestBootSync 延迟完成。
     */
    SysTime_Init();
    /* 收件箱是设备级独立事实数据，必须先于日历建立，避免远程日期消息漏进首轮 RTC 计划。 */
    SysMailbox_Init();
    /*
     * 日历服务必须在配置与时间服务之后建立：它只读取闹钟/日程事实数据，
     * 后续由主循环统一生成 RTC 单槽闹钟和 ESP 定时器兜底计划。
     */
    SysCalendar_Init();
    SysMotion_Init();
    // 地磁与IMU共用Wire1，但拥有独立采样/校准服务；初始化失败不阻止其他系统启动。
    SysMag_Init();
    // 只初始化统一人体运动服务，不在任意开机姿态自动建立人体方向；业务页会显式请求入口对齐。
    SysHumanMotion::Init();
    SysGesture_Init();

    sysAudio.begin();
    sysPower.begin();
    HAL_Init();

    /*
     * 蓝牙指令框架必须先于各应用的 onSystemInit 建立：SYS 组先注册，
     * 随后 appManager.begin() 安装系统应用时，各应用在自己的 onSystemInit 里注册命令组。
     * 设备绑定模块没有一次性初始化入口，在这里显式注册 BIND 组。
     */
    SysCommand_Init();
    SysBLE_RegisterCommands();
    SysDeviceBinding_RegisterCommands();
    appManager.begin(false);

    SysPrescriptTarget_Init();

    sysHaptic.begin();
    SysAutoPush_Init();
    SysBLE_Init();
    sysNfc.begin();

    NetService_Init();

    /*
     * 保留“开机自动同步”体验，但延迟 4 秒触发。
     * 同步内容仍然是完整流程：WiFi -> NTP -> 设备认证 -> 收件箱。
     * 延迟触发的好处是 UI 先进入 loop，用户不会在无网环境下看到首屏卡住。
     */
    NetService_RequestBootSync(4000);

    UIBoot::BeginMenuTransition();
    appManager.launch(AppId::MainMenu);
    appManager.resetIdleTimer();
    Serial.println("[系统] 开机完成，进入主菜单。");
}

void loop()
{
    SysUsbMode::Service();

    // The short startup entrance uses the display clock before regular I2C/storage polling.
    // AppManager still dispatches buttons, encoder events, commands and page changes.
    if (UIBoot::MenuTransitionActive())
    {
        appManager.run();
        delay(1);
        return;
    }

    /*
     * 网络周期维护：
     * - 到点触发开机公共联网周期；
     * - 网络总超时兜底；
     * - 普通模式每 15 分钟重连，手动常驻模式每 5 分钟复用 WiFi；两者执行同一份公共清单。
     *
     * 这里不执行 WiFi.begin 或 HTTP，只做状态判断和任务通知。
     */
    NetService_Update();
    SysDeviceBinding_Update();

    /* 网络核只移交消息；主循环在这里按序持久化并把普通文本送入统一提醒队列。 */
    SysMailbox_Update();

    /*
     * 时间服务只在主循环消费网络结果和访问 RTC。
     * 这样 Core 0 网络任务不会直接碰 Wire1、配置文件或 UI 状态。
     */
    SysTime_Update();
    /* 唯一日历维护点：所有到期判断、优先级和下一唤醒重建都集中在这里。 */
    SysCalendar_Update();
    SysMotion_Update();
    SysMag_Update();
    // 只读取上面两项的缓存；不采样I2C，也不改变SysGesture/Caduceus的动作窗口与坐标锚点。
    SysHumanMotion::Update();
    SysGesture_Update();
    SysRes_Update();

    SysAutoPush_Update();
    appManager.run();
    delay(1);
}
