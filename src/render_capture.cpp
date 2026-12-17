#include "render_capture.h"

#include "host.h"
#include "pose_probe.h"

#include <charconv>
#include <fstream>
#include <string>
#include <utility>

#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/presenter.h>

namespace {
class RenderCapture final : public rex::ui::ImGuiDialog {
 public:
  RenderCapture(rex::ui::ImGuiDrawer* drawer, rex::ui::Presenter* presenter,
                std::filesystem::path path, uint64_t delay)
      : ImGuiDialog(drawer), presenter_(presenter), path_(std::move(path)),
        due_(NbaNowMs() + delay) {}

 protected:
  void OnDraw(ImGuiIO&) override {
    if (NbaNowMs() < due_) return;
    rex::ui::RawImage image;
    // NBAJAM_CAPTURE_FULL=1: the frame as shown, overlays and all (asked for here, copied by
    // the presenter on the next frame, taken on a later draw)
    static const bool full = NbaEnvOn("NBAJAM_CAPTURE_FULL");
    if (full) {
      if (!asked_) {
        rex::ui::RequestPresentedFrameCapture();
        asked_ = true;
        return;
      }
      if (!rex::ui::TakePresentedFrameCapture(image)) return;
    }
    if ((!full && !presenter_->CaptureGuestOutput(image)) || !image.width || !image.height ||
        image.stride < size_t(image.width) * 4 ||
        image.data.size() < (size_t(image.height) - 1) * image.stride +
                                size_t(image.width) * 4) {
      REXLOG_ERROR("render capture: no readable guest image");
      Close();
      return;
    }
    // PPM keeps this diagnostic independent of image encoders and captures
    // actual guest-output dimensions before window scaling or UI overlays.
    std::ofstream out(path_, std::ios::binary);
    out << "P6\n" << image.width << ' ' << image.height << "\n255\n";
    for (uint32_t y = 0; y < image.height && out; ++y) {
      const uint8_t* row = image.data.data() + size_t(y) * image.stride;
      for (uint32_t x = 0; x < image.width; ++x) {
        out.write(reinterpret_cast<const char*>(row + size_t(x) * 4), 3);
      }
    }
    out.close();
    // the players' poses and the camera of the last few frames, beside the picture
    // (NBAJAM_POSE_DUMP=1; tools/pose_research in the editor repo reads it)
    NbaPoseDumpWrite(std::filesystem::path(path_) += ".poses");
    if (out) {
      REXLOG_INFO("render capture: {} x {} -> {}", image.width, image.height,
                  path_.string());
    } else {
      REXLOG_ERROR("render capture: could not write {}", path_.string());
    }
    Close();
  }

 private:
  rex::ui::Presenter* presenter_;
  std::filesystem::path path_;
  uint64_t due_;
  bool asked_ = false;
};
}  // namespace

void NbaRenderCaptureStart(rex::ui::ImGuiDrawer* drawer,
                           rex::ui::Presenter* presenter) {
  const std::string path = NbaEnv("NBAJAM_CAPTURE_PATH");
  if (path.empty() || !drawer || !presenter) return;
  // NBAJAM_CAPTURE_AFTER_MS: one delay, or a comma-separated list; with a list, "%d" in the
  // path becomes the capture's number (1, 2, ...).
  std::string timing = NbaEnv("NBAJAM_CAPTURE_AFTER_MS");
  if (timing.empty()) timing = "60000";
  int index = 0;
  size_t at = 0;
  while (at <= timing.size()) {
    size_t comma = timing.find(',', at);
    if (comma == std::string::npos) comma = timing.size();
    uint64_t delay = 0;
    const auto [end, error] = std::from_chars(timing.data() + at, timing.data() + comma, delay);
    if (error != std::errc{} || end != timing.data() + comma || delay > 600000) {
      REXLOG_ERROR("render capture: delays must be 0..600000 milliseconds");
      return;
    }
    ++index;
    std::string one = path;
    const size_t mark = one.find("%d");
    if (mark != std::string::npos) one.replace(mark, 2, std::to_string(index));
    new RenderCapture(drawer, presenter, NbaPathFromUtf8(one), delay);
    at = comma + 1;
  }
}
