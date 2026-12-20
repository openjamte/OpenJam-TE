#include "render_capture.h"

#include "host.h"
#include "pose_probe.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>
#include <cstdlib>
#include <fstream>
#include <string>
#include <utility>

#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/presenter.h>

namespace {
std::atomic<int> g_events{0};   // NbaRenderCaptureEvent calls so far

class RenderCapture final : public rex::ui::ImGuiDialog {
 public:
  // event > 0: taken at that NbaRenderCaptureEvent call instead of after a delay
  RenderCapture(rex::ui::ImGuiDrawer* drawer, rex::ui::Presenter* presenter,
                std::filesystem::path path, uint64_t delay, int event = 0)
      : ImGuiDialog(drawer), presenter_(presenter), path_(std::move(path)),
        due_(NbaNowMs() + delay), event_(event) {}

 protected:
  void OnDraw(ImGuiIO&) override {
    if (event_ ? g_events.load() < event_ : NbaNowMs() < due_) return;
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
  int event_;
  bool asked_ = false;
};

// NBAJAM_VIDEO_RECORD=file.mp4: a video of the game window as shown (captions and all), straight
// from the frames the presenter shows, through ffmpeg (on the PATH). Screen grabbing can't see
// the Vulkan window on every PC; this needs no desktop at all. 30 frames a second: a frame
// shown for longer is repeated, so the video keeps real time. Beside the video,
// video_start.txt: the local time of its first frame, as the log writes times (for
// tools/cut_demo.py). The video is finished when the game ends (ffmpeg sees its input close).
class VideoRecorder final : public rex::ui::ImGuiDialog {
 public:
  VideoRecorder(rex::ui::ImGuiDrawer* drawer, std::filesystem::path path)
      : ImGuiDialog(drawer), path_(std::move(path)) {
    writer_ = std::thread([this] { Write(); });
    writer_.detach();
  }

 protected:
  void OnDraw(ImGuiIO&) override {
    const uint64_t now = NbaNowMs();
    if (asked_) {
      rex::ui::RawImage image;
      if (!rex::ui::TakePresentedFrameCapture(image)) return;
      asked_ = false;
      if (image.width && image.height && image.stride == size_t(image.width) * 4 &&
          image.data.size() >= image.stride * image.height) {
        std::lock_guard<std::mutex> lock(lock_);
        if (queue_.size() < 6) queue_.push_back({now, std::move(image)});   // else dropped
        ready_.notify_one();
      }
    }
    // the next frame once it's due (a little early: the copy comes a frame later)
    if (!asked_ && now + 8 >= next_) {
      rex::ui::RequestPresentedFrameCapture();
      asked_ = true;
      next_ = std::max(next_ + 33, now);
    }
  }

 private:
  struct Frame {
    uint64_t ms;
    rex::ui::RawImage image;
  };

  void Write() {
    FILE* pipe = nullptr;
    uint32_t w = 0, h = 0;
    uint64_t t0 = 0, written = 0;
    for (;;) {
      Frame f;
      {
        std::unique_lock<std::mutex> lock(lock_);
        ready_.wait(lock, [this] { return !queue_.empty(); });
        f = std::move(queue_.front());
        queue_.pop_front();
      }
      if (!pipe) {
        w = f.image.width & ~1u;
        h = f.image.height & ~1u;
        const std::string log = (path_.parent_path() / "ffmpeg.log").string();
        const std::string cmd =
            "ffmpeg -hide_banner -loglevel warning -y -f rawvideo -pix_fmt rgba -s " +
            std::to_string(w) + "x" + std::to_string(h) +
            " -r 30 -i - -c:v libx264 -preset veryfast -crf 18 -pix_fmt yuv420p \"" +
            path_.string() + "\" 2> \"" + log + "\"";
        pipe = _popen(cmd.c_str(), "wb");
        if (!pipe) {
          REXLOG_ERROR("video record: could not start ffmpeg");
          return;
        }
        t0 = f.ms;
        // the first frame's time, as the log writes it
        const auto sys = std::chrono::system_clock::now() -
                         std::chrono::milliseconds(NbaNowMs() - f.ms);
        const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
        std::tm tm{};
        localtime_s(&tm, &tt);
        char text[64];
        std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &tm);
        const int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                               sys.time_since_epoch()).count() % 1000);
        std::ofstream(path_.parent_path() / "video_start.txt")
            << text << '.' << (ms < 100 ? (ms < 10 ? "00" : "0") : "") << ms << '\n';
        REXLOG_INFO("video record: {} x {} -> {}", w, h, path_.string());
      }
      if (f.image.width < w || f.image.height < h) continue;   // the window shrank: skipped
      // this frame stands until the video reaches its time
      const uint64_t due = (f.ms - t0) * 30 / 1000 + 1;
      for (; written < due; ++written) {
        for (uint32_t y = 0; y < h; ++y) {
          if (std::fwrite(f.image.data.data() + size_t(y) * f.image.stride, 4, w, pipe) != w) {
            REXLOG_ERROR("video record: ffmpeg stopped taking frames");
            _pclose(pipe);
            return;
          }
        }
      }
    }
  }

  std::filesystem::path path_;
  bool asked_ = false;
  uint64_t next_ = 0;
  std::mutex lock_;
  std::condition_variable ready_;
  std::deque<Frame> queue_;
  std::thread writer_;
};
}  // namespace

void NbaRenderCaptureEvent() { g_events.fetch_add(1); }

void NbaRenderCaptureStart(rex::ui::ImGuiDrawer* drawer,
                           rex::ui::Presenter* presenter) {
  if (drawer) {
    const std::string video = NbaEnv("NBAJAM_VIDEO_RECORD");
    if (!video.empty()) new VideoRecorder(drawer, NbaPathFromUtf8(video));
  }
  const std::string path = NbaEnv("NBAJAM_CAPTURE_PATH");
  if (path.empty() || !drawer || !presenter) return;
  // NBAJAM_CAPTURE_AFTER_MS=event:N - captures at the first N moments the game code asks for
  // one (NbaRenderCaptureEvent; e.g. the dunk cam mid-dunk), "%d" in the path numbering them
  const std::string ev = NbaEnv("NBAJAM_CAPTURE_AFTER_MS");
  if (ev.rfind("event", 0) == 0) {
    const int n = ev.size() > 6 ? std::max(1, std::atoi(ev.c_str() + 6)) : 1;
    for (int i = 1; i <= n; ++i) {
      std::string one = path;
      const size_t mark = one.find("%d");
      if (mark != std::string::npos) one.replace(mark, 2, std::to_string(i));
      new RenderCapture(drawer, presenter, NbaPathFromUtf8(one), 0, i);
    }
    return;
  }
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
