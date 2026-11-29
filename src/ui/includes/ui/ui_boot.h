#pragma once

// The setup painter owns the HAL Sprite until Finish/Cancel joins it.
// The subsequent handoff composites live menu frames on the UI loop before push.
namespace UIBoot
{
    bool Begin();
    void Finish();
    void Cancel();
    // Setup arms the handoff immediately before launching the first main menu.
    // The menu renderer composites each live frame; input and services keep running.
    void BeginMenuTransition();
    bool MenuTransitionActive();
    void CompositeMenuFrame();
    void CancelMenuTransition();
}
