#!/usr/bin/env python3
# toques_rapidos.py DIR: from the capture of each frame (DIR/shots/**/f_NNNNN.ppm, toques-rapidos.sh), the frames each tap
# of the script (script= of DIR/ini.antes) waited on a still screen, and the frame where the screen answered. A tap that
# waited long on a still screen can come earlier. Also DIR/video.mp4, at 10 frames a second.
import glob, os, re, subprocess, sys

d = sys.argv[1]
STILL = 1.0   # mean difference (0-255) under which a frame is the same as the frame before


def pixels(path):
    """Every 4th pixel of a P6 PPM, as bytes."""
    data = open(path, "rb").read()
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
    if not m:
        return None
    body = data[m.end():]
    return body[::12]   # 3 bytes a pixel: one channel of every 4th pixel


shots = {}
for p in glob.glob(os.path.join(d, "shots", "**", "f_*.ppm"), recursive=True):
    shots[int(re.search(r"f_(\d+)\.ppm$", p).group(1))] = p
if not shots:
    sys.exit("no shots in %s/shots" % d)
frames = sorted(shots)
diff, last = {}, None
for f in frames:
    px = pixels(shots[f])
    if px and last and len(px) == len(last):
        diff[f] = sum(abs(a - b) for a, b in zip(px, last)) / len(px)
    last = px
moving = [f for f in frames if diff.get(f, 0) >= STILL]

script = ""
for l in open(os.path.join(d, "ini.antes"), encoding="utf-8", errors="replace"):
    if l.startswith("script="):
        script = l.split("=", 1)[1].strip()
taps = [(int(m.group(1)), m.group(2)) for m in re.finditer(r"(\d+)f:(\w+)", script)]

print("frames %d to %d, %d shots, %d with a change of %.1f or more" % (frames[0], frames[-1], len(frames), len(moving), STILL))
print("%6s %6s %8s %7s %9s" % ("tap", "mask", "still", "waited", "answer"))
for t, mask in taps:
    if t > frames[-1]:
        print("%6d %6s   (after the last shot)" % (t, mask))
        continue
    before = [f for f in moving if f <= t]
    since = before[-1] if before else frames[0]
    after = [f for f in moving if t < f <= t + 30]
    print("%6d %6s %8d %6.1fs %9s" % (t, mask, since, (t - since) / 10, after[0] if after else "none"))

# the video, with the frames in order (a frame with no shot is missing, so 10 fps is near the game's time)
lst = os.path.join(d, "frames.txt")
with open(lst, "w") as f:
    for n in frames:
        f.write("file '%s'\nduration 0.1\n" % shots[n])
subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "concat", "-safe", "0", "-i", lst, "-vf", "format=yuv420p",
                "-r", "10", os.path.join(d, "video.mp4")], check=False)
print("video: %s" % os.path.join(d, "video.mp4"))
