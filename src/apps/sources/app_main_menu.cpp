/*
【模块职责】主菜单。把16个顶层功能入口映射到AppId跳转，包括指令、纺织机、日程、闹钟、TT2、番茄、硬币、双蛇杖、抽卡、档案、使用者、海、业力和设置。
【阅读提示】本文件注释按“对外接口说明在 .h、内部实现步骤在 .cpp”的原则补充；注释描述当前代码实际行为，不把未实现功能写成已实现。
*/
// 文件：src/apps/app_main_menu.cpp
#include "apps/app_menu_base.h"
#include "lang/ui_strings.h"
#include "ui/ui_boot.h"

class AppMainMenu : public AppMenuBase
{
private:
    // 【函数说明】记住主菜单退出时的选中项；onCreate 重建时恢复，避免每次回主菜单都停在首项。
    int saved_selection = 0;

protected:
    // 【函数说明】主菜单被压栈进子页或切换去其他页面前，记录当前位置。
    void onBackground() override
    {
        UIBoot::CancelMenuTransition();
        saved_selection = current_selection;
        AppMenuBase::onBackground();
    }

    // 【函数说明】主菜单被销毁重建前记录当前位置，供下次 onCreate 恢复。
    void onDestroy() override
    {
        UIBoot::CancelMenuTransition();
        saved_selection = current_selection;
        AppMenuBase::onDestroy();
    }

    // 【函数说明】先按基类归零，再用记忆的选项恢复位置并重绘首帧。
    void onCreate() override
    {
        AppMenuBase::onCreate();
        int count = getMenuCount();
        if (saved_selection > 0 && saved_selection < count)
        {
            current_selection = saved_selection;
            onResume();
        }
    }

    void onLoop() override
    {
        const bool entering = UIBoot::MenuTransitionActive();
        menu_redraw_pending |= entering;
        // The display's TE already paces the handoff; avoid adding a second deadline.
        if (entering) menu_frame_gate.reset(0);
        AppMenuBase::onLoop();
    }

    void onKnob(int delta) override
    {
        UIBoot::CancelMenuTransition();
        AppMenuBase::onKnob(delta);
    }

    // 【函数说明】返回16个主菜单入口，数量必须与UIStrings和下方路由保持一致。
    int getMenuCount() override { return 16; }

    const char *getTitle() override
    {
        return UIStrings::MainMenuTitle(appManager.getLanguage());
    }

    const char *getItemText(int index) override
    {
        return UIStrings::MainMenuItem(appManager.getLanguage(), index);
    }

// 【函数说明】把主菜单 index 映射到 AppId：进入指令、日程、闹钟、TT2、番茄、硬币、抽卡、档案和设置。
void onItemClicked(int index) override
    {
        if (index == 0)
            appManager.push(AppId::Prescript);
        else if (index == 1)
            appManager.push(AppId::Loom);
        else if (index == 2)
            appManager.push(AppId::Schedule);
        else if (index == 3)
            appManager.push(AppId::Alarm);
        else if (index == 4)
            appManager.push(AppId::Countdown); 
        else if (index == 5)
            appManager.push(AppId::Pomodoro);
        else if (index == 6)
            appManager.push(AppId::CoinFlip);
        else if (index == 7)
            appManager.push(AppId::Caduceus);
        else if (index == 8)
            appManager.push(AppId::Gacha); // 路由到抽卡模拟器
        else if (index == 9)
            appManager.push(AppId::PrescriptList);
        else if (index == 10)
            appManager.push(AppId::PushSetting);
        else if (index == 11)
            appManager.push(AppId::PrescriptTarget);
        else if (index == 12)
            appManager.push(AppId::Sea);
        else if (index == 13)
            appManager.push(AppId::Karma);
        else if (index == 14)
            appManager.push(AppId::SystemSettings);
        else if (index == 15)
            appManager.launch(AppId::Standby);
    }

    // 【函数说明】主菜单长按直接进入待机页，等同于手动让终端休眠。销毁前由 onDestroy 记录选中项。
    void onLongPressed() override { appManager.launch(AppId::Standby); }
};

AppMainMenu instanceMainMenu;
AppBase *appMainMenu = &instanceMainMenu;
