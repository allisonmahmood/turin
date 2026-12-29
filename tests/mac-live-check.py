#!/usr/bin/env python3
"""Requests and verdicts for tests/mac-live.sh. Standard library only; needs ffmpeg on PATH.

request TARGET.json screen|area|window MICS   prints a recording request (src/record-request.h)
places TARGET.json                            prints a point of the target in the open, one under
                                              the cover, and Edit on the card, from the screen's
                                              top left
check DIRECTORY X Y MICS                      judges what mac-live.sh left there; X Y is the
                                              covered point, MICS as for the requests
"""

import array
import json
import subprocess
import sys
from pathlib import Path

BACK, TARGET, COVER = (20, 60, 160), (30, 160, 60), (200, 40, 40)
WHITE = (255, 255, 255)


def request(target, kind, mics):
    shown = json.loads(Path(target).read_text())
    whole = {"areaX": 0, "areaY": 0, "areaWidth": shown["width"], "areaHeight": shown["height"]}
    window = {"areaX": shown["x"], "areaY": shown["y"], "areaWidth": shown["w"], "areaHeight": shown["h"]}
    # All of it over the flat back window, so every pixel's colour is known.
    area = {"areaX": 700, "areaY": 100, "areaWidth": 301, "areaHeight": 201}
    asked = {
        "monitor": shown["name"] or "display", "display": shown["display"],
        "monitorX": 0, "monitorY": 0, "monitorWidth": shown["width"], "monitorHeight": shown["height"],
        "scale": shown["scale"], "transform": 0, "camera": "", "desktopAudio": True,
        "mic": "BlackHole2ch_UID" if int(mics) else "",
        **{"screen": whole, "area": area, "window": window}[kind],
    }
    if kind == "window":
        asked["window"] = shown["window"]
    print(json.dumps(asked))


def places(target):
    shown = json.loads(Path(target).read_text())
    if not shown["events"]:
        sys.exit("This Mac lets nobody work its mouse and keyboard.")
    # The cover starts 120 points in and 40 below the target's bottom, and is 320 high.
    print(shown["x"] + 50, shown["y"] + shown["h"] - 40, shown["x"] + 240, shown["y"] + shown["h"] - 60,
          shown["width"] - 114, shown["height"] - 82)


def ffmpeg(*args):
    return subprocess.run(["ffmpeg", "-v", "error", *args], check=True, stdout=subprocess.PIPE).stdout


class Movie:
    def __init__(self, path):
        self.path = str(path)
        probed = json.loads(subprocess.run(
            ["ffprobe", "-v", "error", "-show_streams", "-of", "json", self.path],
            check=True, stdout=subprocess.PIPE).stdout)
        self.streams = probed["streams"]
        self.names = [s.get("tags", {}).get("title", "") for s in self.streams]
        self.width, self.height = self.streams[0]["width"], self.streams[0]["height"]
        self.length = float(self.streams[0]["duration"])

    def frames(self, rate, width, height, crop=""):
        """RGB frames at `rate`, each averaged down to width by height."""
        raw = ffmpeg("-i", self.path, "-map", "0:v:0", "-vf",
                     f"fps={rate}:start_time=0,{crop}scale={width}:{height}:flags=area",
                     "-f", "rawvideo", "-pix_fmt", "rgb24", "-")
        size = width * height * 3
        frames = [raw[i:i + size] for i in range(0, len(raw) - size + 1, size)]
        return frames[:int(self.length * rate)]

    def onsets(self, title):
        """When the track turns loud."""
        track = [s for s, name in zip(self.streams, self.names) if s["codec_type"] == "audio"].index(
            self.streams[self.names.index(title)])
        pcm = array.array("h", ffmpeg("-i", self.path, "-map", f"0:a:{track}", "-af",
                                      "aresample=async=1:first_pts=0", "-ac", "1", "-ar", "48000",
                                      "-f", "s16le", "-"))
        found, quiet = [], -1.0
        for i in range(0, len(pcm), 24):
            if max(map(abs, pcm[i:i + 24]), default=0) > 1500:
                if i / 48000 - quiet > 0.3:
                    found.append(i / 48000)
                quiet = i / 48000
        return found


problems = []


def expect(ok, what):
    print(("ok    " if ok else "FAIL  ") + what)
    if not ok:
        problems.append(what)


def near(pixel, colour, slack=14):
    return all(abs(a - b) <= slack for a, b in zip(pixel, colour))


def pixels(frame):
    return [tuple(frame[i:i + 3]) for i in range(0, len(frame), 3)]


def flashes(frames, rate):
    """When the first pixel turns white, and for how long."""
    lit = [near(pixels(f)[0], WHITE, 40) for f in frames]
    starts = [i for i in range(1, len(lit)) if lit[i] and not lit[i - 1]]
    return [(i / rate, (lit + [False]).index(False, i) / rate - i / rate) for i in starts]


def in_step(movie, seen, title):
    heard = movie.onsets(title)
    pairs = [(min(heard, key=lambda h: abs(h - s), default=99), s) for s, _ in seen]
    off = [round(h - s, 3) for h, s in pairs]
    # A hosted Mac draws some flashes late, by a tenth of a second or two. None shows before its
    # sound, but for the little longer that playing one takes: a picture that does has the wrong time.
    expect(len(off) >= 2 and len({h for h, _ in pairs}) == len(off) and min(off) >= -0.25 and max(off) <= 0.1,
           f"{title} is in step with the picture: {off} s")


def picture(path, crop=""):
    """An image's size, and its pixels averaged down to 24 by 16."""
    size = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "stream=width,height", "-of",
                           "csv=p=0", str(path)], check=True, stdout=subprocess.PIPE).stdout
    raw = ffmpeg("-i", str(path), "-vf", f"{crop}scale=24:16:flags=area", "-f", "rawvideo",
                 "-pix_fmt", "rgb24", "-")
    return tuple(map(int, size.decode().strip().split(","))), pixels(raw)


def check(directory, covered_x, covered_y, mics):
    out = Path(directory)
    shown = json.loads((out / "target.json").read_text())
    native = lambda size: int(round(size * shown["scale"])) // 2 * 2

    screen = Movie(out / "screen.mov")
    expect((screen.width, screen.height) == (native(shown["width"]), native(shown["height"])),
           f"the whole screen at its own size: {screen.width}x{screen.height}")
    sounds = ["Microphone", "Desktop"] if int(mics) else ["Desktop"]
    expect(set(screen.names) == {"Screen", *sounds}, f"named tracks: {screen.names}")
    # Not one whose sound may lie outside the movie.
    seen = [(at, length) for at, length in flashes(screen.frames(60, 1, 1, "crop=iw/8:ih/8:0:ih*6/8,"), 60)
            if 0.3 < at < screen.length - 0.5]
    expect(len(seen) >= 3 and max(length for _, length in seen) <= 0.3,
           f"flashes as short as they were: {[(round(at, 2), round(length, 2)) for at, length in seen]}")
    for title in sounds:
        if title in screen.names:
            in_step(screen, seen, title)
    # The HUD sits at the bottom of a whole screen, the countdown was in its middle: over the back
    # window alone, any pixel of either would show.
    wide, high = shown["width"], shown["height"]
    crop = f"crop={native(300)}:{native(60)}:{native(wide / 2 - 150)}:{native(high - 74)},"
    strange = {p for f in screen.frames(4, 60, 12, crop) for p in pixels(f) if not (near(p, BACK, 24) or near(p, WHITE, 40))}
    expect(not strange, f"no Turin pixel where its HUD is: {sorted(strange)[:4]}")
    under, beside = (
        [pixels(f)[0] for f in screen.frames(60, 1, 1, f"crop={native(w)}:{native(24)}:{native(wide / 2 + x)}:{native(high - 58)},")]
        for x, w in ((-50, 100), (-130, 60)))
    torn = [round(i / 60, 2) for i, (a, b) in enumerate(zip(under, beside)) if not near(a, b, 40)]
    expect(not torn, f"what is under the HUD changes with the rest: {torn}")

    area = Movie(out / "area.mov")
    expect((area.width, area.height) == (native(301), native(201)), f"the area alone: {area.width}x{area.height}")
    strange = {p for f in area.frames(5, 16, 10) for p in pixels(f) if not (near(p, BACK, 24) or near(p, WHITE, 40))}
    expect(not strange, f"nothing in it but what was there: {sorted(strange)[:4]}")

    window = Movie(out / "window.mov")
    expect((window.width, window.height) == (native(shown["w"]), native(shown["h"])),
           f"the window alone: {window.width}x{window.height}")
    frames = window.frames(5, 24, 16)
    red = [i / 5 for i, f in enumerate(frames) if any(near(p, COVER, 40) for p in pixels(f))]
    blue = [i / 5 for i, f in enumerate(frames) if any(near(p, BACK, 30) for p in pixels(f))]
    middle = [pixels(f)[8 * 24 + 12] for f in frames]
    expect(not red, f"what covers it is not in it: {red}")
    expect(not blue, f"nor what is behind it as it moves: {blue}")
    expect(sum(near(p, TARGET, 24) or near(p, WHITE, 40) for p in middle) >= len(middle) * 0.9,
           "it is what was recorded all along")
    closed = Movie(out / "closed.mov")
    expect(1 < closed.length < 9, f"closing it ended its recording, which was kept: {closed.length:.1f} s")

    spot = f"crop={native(20)}:{native(20)}:{native(float(covered_x) - 10)}:{native(float(covered_y) - 10)},"
    seen = picture(out / "picker-screen.png", spot)[1]
    expect(all(near(p, TARGET, 30) or near(p, WHITE, 40) for p in seen),
           f"a covered window comes to the front in the picker: {seen[0]}")
    size, seen = picture(out / "clicked.png")
    expect(not any(near(p, COVER, 60) for p in seen) and any(near(p, TARGET, 30) or near(p, WHITE, 40) for p in seen),
           f"a clicked window's screenshot has nothing of what covers it: {size}")
    picked = Movie(out / "picked.mov")
    expect((picked.width, picked.height) == (native(shown["w"]), native(shown["h"])),
           f"a window clicked in the picker is recorded alone: {picked.width}x{picked.height}, {picked.length:.1f} s")
    expect(not any(near(p, COVER, 40) for f in picked.frames(3, 24, 16) for p in pixels(f)),
           "with nothing of what covers it")

    # The desktop at the screen's left edge: dimmed under the editor, itself again without it.
    edge = f"crop={native(8)}:{native(60)}:0:{native(high / 2)},"
    bare = lambda name: all(near(p, BACK) or near(p, WHITE, 8) for p in picture(out / f"{name}-screen.png", edge)[1])
    expect(bare("after") and not bare("editor"), "Edit on the card opens the editor over the dimmed desktop")
    expect(bare("escaped"), "Escape closes it, whichever app is in front")

    for movie in out.glob("*.mov"):
        ffmpeg("-y", "-i", str(movie), "-vf", "fps=1,scale=480:-2,tile=5x3", "-frames:v", "1",
               str(movie.with_suffix(".png")))
    if problems:
        sys.exit(f"{len(problems)} checks failed")
    print("All checks passed.")


if __name__ == "__main__":
    {"request": request, "places": places, "check": check}[sys.argv[1]](*sys.argv[2:])
