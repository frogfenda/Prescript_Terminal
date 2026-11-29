#pragma once
#include "ui/boot/ui_menu_entrance.h"

// The setup painter owns the HAL Sprite until Finish/Cancel joins it.
// The subsequent handoff fades the held emblem, then builds the live menu geometry.
namespace UIBoot
{
    bool Begin();
    void Finish();
    void Cancel();
    // Setup arms the handoff immediately before launching the first main menu.
    // The menu renderer consumes the entrance phases; input stays responsive.
    void BeginMenuTransition();
    bool MenuTransitionActive();
    void CancelMenuTransition();
    struct MenuEntrance
    {
        float frame, rope, outline, fill, text;
        explicit MenuEntrance(float value = 1) : frame(value), rope(value), outline(value), fill(value), text(value) {}
    };
    // Call once at the start of a menu draw. True means the emblem fade was drawn.
    bool DrawMenuBackdrop();
    MenuEntrance GetMenuEntrance();
    UIMenuEntrance::Span GetLineGrowth(uint32_t key);
    UIMenuEntrance::RopeGrowth GetRopeGrowth(unsigned strand);
    float GetMenuTextAlpha(uint32_t key);
}
