"""Cut a recording of the demo (src/demo_mode.cpp): the full video with sound, a clip per caption, and YouTube chapters.

    python cut_demo.py GAME_LOG OUT_DIR

OUT_DIR has demo_video.mp4 (the window, from ffmpeg), demo_audio.raw (the game's sound, f32le
48 kHz stereo) and video_start.txt (when the video began). The game log gives when the sound
began ("audio record: started"), when the match began ("demo: 0.0 s match started") and each
caption's time from there.
"""
import datetime
import os
import re
import subprocess
import sys

log, out = sys.argv[1], sys.argv[2]
stamp = lambda s: datetime.datetime.strptime(s, "%Y-%m-%d %H:%M:%S.%f")
lines = open(log, encoding="utf-8", errors="replace").read().splitlines()
when = lambda l: stamp(l[1:24])

audio_at = match_at = stop_at = None
captions = []
dunks = []   # "demo: X s a dunk": when a scene's wait for a dunk ended
missed = []  # "demo: X s no dunk in time": a dunk scene that got none
for l in lines:
    if "audio record: started" in l and audio_at is None:
        audio_at = when(l)
    if "demo: 0.0 s match started" in l:
        match_at = when(l)
        captions = []
        dunks = []
    d = re.search(r"demo: ([\d.]+) s a dunk", l)
    if d and match_at:
        dunks.append(float(d.group(1)))
    d = re.search(r"demo: ([\d.]+) s no dunk in time", l)
    if d and match_at:
        missed.append(float(d.group(1)))
    m = re.search(r"demo: ([\d.]+) s (caption|title): (.*)$", l)
    if m and match_at:
        captions.append((float(m.group(1)), m.group(3)))
    if "demo: stopped" in l and match_at:
        stop_at = when(l)
video_at = stamp(open(os.path.join(out, "video_start.txt")).read().strip())
assert match_at, "the match never started"
v = lambda t: (t - video_at).total_seconds()
dur = float(subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration", "-of", "csv=p=0",
                            os.path.join(out, "demo_video.mp4")], capture_output=True, text=True).stdout)
start = max(0.0, v(match_at) - 1.0)
end = min(dur, v(stop_at) + 1.0) if stop_at else dur
print("video %.1f s; match at %.1f s; demo to %.1f s; sound from %s" % (dur, v(match_at), end,
      "%.2f s" % v(audio_at) if audio_at else "none"))

# The full demo, with its sound lined up
full = os.path.join(out, "OpenJamTE_demo_full.mp4")
cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-i", os.path.join(out, "demo_video.mp4")]
raw = os.path.join(out, "demo_audio.raw")
if audio_at and os.path.exists(raw):
    cmd += ["-itsoffset", "%.3f" % v(audio_at), "-f", "f32le", "-ar", "48000", "-ac", "2", "-i", raw,
            "-map", "0:v", "-map", "1:a", "-c:a", "aac", "-b:a", "192k"]
cmd += ["-ss", "%.3f" % start, "-to", "%.3f" % end, "-c:v", "libx264", "-preset", "medium", "-crf", "18",
        "-pix_fmt", "yuv420p", "-movflags", "+faststart", full]
subprocess.run(cmd, check=True)
print("full:", full)

# A clip per caption, from the full video
clips = os.path.join(out, "clips")
os.makedirs(clips, exist_ok=True)
base = v(match_at) - start   # where the match begins in the full video
marks = [(0.0, "Intro")]
for i, (t, label) in enumerate(captions):
    a = base + t
    b = base + captions[i + 1][0] if i + 1 < len(captions) else end - start
    title = label.split("|")[0].strip()
    # a scene that waited long for a dunk starts 6 s before it (the caption stays up meanwhile);
    # the chapter still starts at the caption
    nxt = captions[i + 1][0] if i + 1 < len(captions) else 1e9
    waited = [d for d in dunks if t <= d < nxt and d - t > 10]
    chapter = a
    if waited:
        a = base + waited[0] - 6
    elif [d for d in missed if t <= d < nxt]:
        b = min(b, a + 10)   # no dunk came: just its first 10 s
        print("  (no dunk in %s)" % title)
    name = "%02d_%s.mp4" % (i + 1, re.sub(r"[^A-Za-z0-9]+", "_", title).strip("_"))
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-ss", "%.3f" % a, "-to", "%.3f" % b,
                    "-i", full, "-c:v", "libx264", "-preset", "medium", "-crf", "18", "-pix_fmt", "yuv420p",
                    "-c:a", "aac", "-b:a", "192k", os.path.join(clips, name)], check=True)
    if i:
        marks.append((chapter, title))
    print("  %s  %.1f-%.1f s" % (name, a, b))
# YouTube chapters: each at least 10 s, so short sections join the one before ("A / B")
merged = []
for t, title in marks:
    if merged and t - merged[-1][0] < 10.0:
        merged[-1][1].append(title)
    else:
        merged.append([t, [title]])
chapters = ["%d:%02d %s" % (int(t) // 60, int(t) % 60, " / ".join(names)) for t, names in merged]
open(os.path.join(out, "chapters.txt"), "w", encoding="utf-8").write("\n".join(chapters) + "\n")
print("chapters:", os.path.join(out, "chapters.txt"))
