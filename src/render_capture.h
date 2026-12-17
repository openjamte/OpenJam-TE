#pragma once

namespace rex::ui {
class ImGuiDrawer;
class Presenter;
}

// For NBAJAM_CAPTURE_AFTER_MS=event:N: now is a moment worth a picture (any thread).
void NbaRenderCaptureEvent();

// Optional, one-shot capture of the game's own rendered image. No desktop APIs.
void NbaRenderCaptureStart(rex::ui::ImGuiDrawer* drawer,
                           rex::ui::Presenter* presenter);
