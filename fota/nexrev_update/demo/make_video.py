#!/usr/bin/env python3
"""make_video.py: cut a demo screen recording, add the voice-over and text markers.

  demo/tts/.venv/bin/python demo/make_video.py NARRATION.json OUT.mp4 [--check]

NARRATION.json lists segments of the source video ("in"/"out", seconds); the
video between segments is cut. Each segment has "sentences" (or one "text"):
  {"text": "...", "mark": ["pattern", ...], "win": "host"|"target", "pick": "last"|"all"}
Per segment:
  - each sentence is spoken with Kokoro (voice and speed from the file);
  - the segment is made as long as its speech plus short pauses:
      video longer  -> played faster (at most MAX_SPEED x, "▶▶ N×" badge)
      video shorter -> normal speed, then the last frame is held;
  - while a sentence is spoken, the frames are read with macOS Vision OCR
    (demo/ocr.swift, about once a second) and each "mark" pattern found in
    its window (host = left half, target = right half) is covered with a
    yellow highlighter. Patterns match on letters and digits only (case,
    spaces and punctuation are ignored, so OCR slips in brackets or quotes
    don't matter). pick "last" marks the lowest (newest) match per pattern.
--check: speech timing and OCR only; reports every mark that is never found.
Needs ffmpeg and swiftc; kokoro-onnx, soundfile and Pillow from demo/tts/.venv.
"""

import difflib
import json
import os
import re
import subprocess
import sys

import numpy as np
import soundfile as sf
from kokoro_onnx import Kokoro
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
MAX_SPEED = 4.0
LEAD, GAP, TAIL = 0.4, 0.25, 0.6   # silence before, between and after sentences
FPS = 15
SAMPLE = 1.0                        # OCR about once per second of output
SPLIT_X = 1280                      # host window left of this, target right
MARK_COLOR = "0xFFE600@0.42"
FONT = "/System/Library/Fonts/Menlo.ttc"


def run(cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)


def norm(s):
    return re.sub(r"[^0-9a-z]", "", s.lower())


def badge(path, text):
    font = ImageFont.truetype(FONT, 44)
    w, h = 260, 80
    img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle((0, 0, w - 1, h - 1), radius=16, fill=(20, 20, 20, 210), outline=(255, 200, 0, 255), width=3)
    d.text(((w - d.textlength(text, font=font)) / 2, 14), text, font=font, fill=(255, 200, 0, 255))
    img.save(path)


class OCR:
    """OCR of source frames, cached on disk (one TSV per frame)."""

    def __init__(self, src, work):
        self.src, self.dir = src, os.path.join(work, "ocr")
        os.makedirs(self.dir, exist_ok=True)
        self.bin = os.path.join(work, "ocr-bin")
        if not os.path.exists(self.bin):
            run(["swiftc", "-O", os.path.join(HERE, "ocr.swift"), "-o", self.bin])

    def key(self, t):
        return "%08.2f" % t

    # Vision misses light-on-dark text on a mostly black frame: read each
    # window on its own, with the colours inverted.
    WINDOWS = (("host", 0), ("target", SPLIT_X))

    def prefetch(self, times):
        todo = [t for t in sorted(set(times)) if not os.path.exists(os.path.join(self.dir, self.key(t) + "-target-2x.tsv"))]
        pngs = []
        for t in todo:
            for name, x0 in self.WINDOWS:
                for scale in (1, 2):
                    png = os.path.join(self.dir, "%s-%s-%dx.png" % (self.key(t), name, scale))
                    run(["ffmpeg", "-y", "-hide_banner", "-ss", "%.3f" % t, "-i", self.src, "-frames:v", "1",
                         "-vf", "crop=%d:ih:%d:0,negate,scale=iw*%d:ih*%d:flags=lanczos" % (SPLIT_X, x0, scale, scale), png])
                    pngs.append(png)
        for i in range(0, len(pngs), 40):
            out = subprocess.run([self.bin] + pngs[i:i + 40], check=True, capture_output=True, text=True).stdout
            cur = None
            buf = {}
            for line in out.splitlines():
                if line.startswith("## "):
                    cur = line[3:]
                    buf[cur] = []
                elif cur:
                    buf[cur].append(line)
            for png, lines in buf.items():
                with open(png[:-4] + ".tsv", "w") as f:
                    f.write("\n".join(lines) + "\n")
                os.remove(png)

    def fragments(self, t):
        frags = []
        for name, x0 in self.WINDOWS:
            for scale in (1, 2):
                with open(os.path.join(self.dir, "%s-%s-%dx.tsv" % (self.key(t), name, scale))) as f:
                    for line in f:
                        p = line.rstrip("\n").split("\t", 4)
                        if len(p) == 5:
                            x, y, w, h = (float(v) / scale for v in p[:4])
                            frags.append((x + x0, y, w, h, p[4]))
        return frags


def best_match(nt, np_, strict_digits=False):
    """(start, end) of np_ in nt: exact, or for patterns of 8+ characters the
    closest window with at least 85 % similarity (OCR misreads a character)."""
    k = nt.find(np_)
    if k >= 0:
        return k, k + len(np_)
    if len(np_) < 8 or len(nt) < len(np_) - 2:
        return None
    best = (0.0, None)
    for L in (len(np_) - 1, len(np_), len(np_) + 1):
        for i in range(0, max(1, len(nt) - L + 1)):
            r = difflib.SequenceMatcher(None, nt[i:i + L], np_, autojunk=False).ratio()
            if r > best[0]:
                best = (r, (i, i + L))
    if best[0] < 0.85:
        return None
    # a misread letter is fine, a different number is not (1.0.1 vs 1.0.2)
    i, j = best[1]
    if strict_digits and re.sub(r"\D", "", nt[i:j]) != re.sub(r"\D", "", np_):
        return None
    return best[1]


def find(frags, pattern, win, pick):
    """Boxes (x, y, w, h) of pattern in the fragments of window win."""
    np_ = norm(pattern)
    version = re.search(r"\d\.\d", pattern) is not None   # e.g. "1.0.2": its digits must match exactly
    hits = []
    for x, y, w, h, text in frags:
        if (win == "host") != (x < SPLIT_X) or not text:
            continue
        low = text.lower()
        idx = [i for i, c in enumerate(low) if c.isascii() and c.isalnum()]
        nt = "".join(low[i] for i in idx)
        m = best_match(nt, np_, version)
        if not m:
            continue
        a, b = idx[m[0]], idx[min(m[1], len(idx)) - 1] + 1   # matched span in the original text
        cw = w / len(text)                                    # monospace: width per character
        box = (round(x + a * cw), round(y), round((b - a) * cw), round(h))
        # the 1x and 2x readings find the same text: keep one box per spot
        if not any(abs(box[0] - o[0]) < 12 and abs(box[1] - o[1]) < 8 for o in hits):
            hits.append(box)
    if pick == "last" and hits:
        hits = [max(hits, key=lambda r: r[1])]
    return hits


def main():
    args = [a for a in sys.argv[1:] if a != "--check"]
    check = "--check" in sys.argv
    if len(args) != 2:
        sys.exit(__doc__)
    spec_path, out = args[0], os.path.abspath(args[1])
    spec = json.load(open(spec_path))
    src = os.path.join(os.path.dirname(os.path.abspath(spec_path)), spec["video"])
    work = os.path.splitext(out)[0] + ".parts"
    os.makedirs(work, exist_ok=True)
    tts = Kokoro(os.path.join(HERE, "tts/models/kokoro-v1.0.onnx"), os.path.join(HERE, "tts/models/voices-v1.0.bin"))
    ocr = OCR(src, work)

    # 1. speech and timing
    plan = []
    for i, seg in enumerate(spec["segments"]):
        sents = seg.get("sentences") or [{"text": seg["text"]}]
        t, timed, audio, sr = LEAD, [], [], 24000
        for s in sents:
            samples, sr = tts.create(s["text"], voice=spec["voice"], speed=spec.get("speed", 1.0), lang="en-us")
            d = len(samples) / sr
            timed.append((t, t + d, s))
            audio.append((t, samples))
            t += d + GAP
        target = t - GAP + TAIL
        v = seg["out"] - seg["in"]
        speed, hold = (min(v / target, MAX_SPEED), 0.0) if v > target else (1.0, target - v)
        dur = v / speed + hold
        wav = os.path.join(work, "seg%02d.wav" % i)
        buf = np.zeros(int(dur * sr) + 1, dtype=np.float32)
        for start, samples in audio:
            o = int(start * sr)
            n = min(len(samples), len(buf) - o)
            buf[o:o + n] = samples[:n]
        sf.write(wav, buf, sr)
        plan.append(dict(i=i, seg=seg, timed=timed, speed=speed, hold=hold, dur=dur, v=v, wav=wav))

    def src_time(p, t):
        return round(p["seg"]["in"] + min(t * p["speed"], p["v"] - 0.2), 1)

    # 2. OCR samples for every marked sentence
    samples = []
    for p in plan:
        for a, b, s in p["timed"]:
            if "mark" not in s:
                continue
            ts, t = [], a
            while t < b:
                ts.append(t)
                t += SAMPLE
            s["_samples"] = [(t0, min(t0 + SAMPLE, b), src_time(p, t0)) for t0 in ts]
            samples += [st for _, _, st in s["_samples"]]
    print("OCR of %d frames..." % len(set(samples)), flush=True)
    ocr.prefetch(samples)

    # 3. marker boxes per sentence
    missing = 0
    for p in plan:
        p["boxes"] = []
        for a, b, s in p["timed"]:
            if "mark" not in s:
                continue
            found = set()
            per = []   # per sample: {pattern: [boxes]}
            for t0, t1, st in s["_samples"]:
                frags = ocr.fragments(st)
                per.append({pat: find(frags, pat, s.get("win", "host"), s.get("pick", "last")) for pat in s["mark"]})
            for pat in s["mark"]:
                seen = [k for k, d in enumerate(per) if d[pat]]
                if seen:
                    found.add(pat)
                for k in range(len(per)):
                    if per[k][pat]:
                        continue
                    prev = next((per[j][pat] for j in range(k - 1, -1, -1) if per[j][pat]), None)
                    nxt = next((per[j][pat] for j in range(k + 1, len(per)) if per[j][pat]), None)
                    if prev and (prev == nxt or (nxt is None and k - max(j for j in seen if j < k) <= 1)):
                        per[k][pat] = prev
            for (t0, t1, st), d in zip(s["_samples"], per):
                boxes = [b for pat in s["mark"] for b in d[pat]]
                for bx in boxes:
                    # extend the same box if it was shown in the interval just before
                    prev = next((o for o in reversed(p["boxes"]) if o[0] == bx and abs(o[2] - t0) < 1e-6), None)
                    if prev:
                        prev[2] = t1
                    else:
                        p["boxes"].append([bx, t0, t1])
            for pat in s["mark"]:
                if pat not in found:
                    missing += 1
                    print("  NOT FOUND seg %d (src %d-%d) %s: %r  in: %s"
                          % (p["i"], p["seg"]["in"], p["seg"]["out"], s.get("win", "host"), pat, s["text"][:60]))
        print("%2d  source %4.0f-%4.0f s  speed %.2fx  hold %4.1f s  -> %5.1f s  markers %d"
              % (p["i"], p["seg"]["in"], p["seg"]["out"], p["speed"], p["hold"], p["dur"], len(p["boxes"])), flush=True)
    total = sum(p["dur"] for p in plan)
    print("total %d:%02d, %d marks not found" % (total // 60, total % 60, missing))
    if check:
        return

    # 4. encode
    parts = []
    for p in plan:
        vf = "setpts=PTS/%.4f,fps=%d" % (p["speed"], FPS)
        if p["hold"] > 0:
            vf += ",tpad=stop_mode=clone:stop_duration=%.3f" % p["hold"]
        for (x, y, w, h), t0, t1 in p["boxes"]:
            vf += (",drawbox=x=%d:y=%d:w=%d:h=%d:color=%s:t=fill:enable='between(t,%.3f,%.3f)'"
                   % (x - 5, y - 3, w + 10, h + 6, MARK_COLOR, t0, t1))
        inputs = ["-ss", "%.3f" % p["seg"]["in"], "-t", "%.3f" % p["v"], "-i", src, "-i", p["wav"]]
        if p["speed"] > 1.15:
            png = os.path.join(work, "badge%02d.png" % p["i"])
            badge(png, "▶▶ %.1f×" % p["speed"] if p["speed"] < 3.95 else "▶▶ 4×")
            inputs += ["-i", png]
            fc = "[0:v]%s[v0];[v0][2:v]overlay=W-w-40:H-h-60[v]" % vf
        else:
            fc = "[0:v]%s[v]" % vf
        fc += ";[1:a]aresample=48000[a]"
        part = os.path.join(work, "part%02d.mp4" % p["i"])
        run(["ffmpeg", "-y", "-hide_banner"] + inputs + [
            "-filter_complex", fc, "-map", "[v]", "-map", "[a]", "-t", "%.3f" % p["dur"],
            "-c:v", "libx264", "-preset", "medium", "-crf", "20", "-pix_fmt", "yuv420p", "-r", str(FPS),
            "-c:a", "aac", "-b:a", "160k", "-ar", "48000", "-ac", "1", part])
        parts.append(part)
        print("encoded part %d" % p["i"], flush=True)

    lst = os.path.join(work, "list.txt")
    with open(lst, "w") as f:
        for part in parts:
            f.write("file '%s'\n" % part)
    # join; one loudness normalisation over the whole narration (Kokoro peaks at 0 dB)
    run(["ffmpeg", "-y", "-hide_banner", "-f", "concat", "-safe", "0", "-i", lst, "-c:v", "copy",
         "-af", "loudnorm=I=-16:TP=-1.5:LRA=11,aresample=48000", "-c:a", "aac", "-b:a", "160k",
         "-movflags", "+faststart", out])
    print("wrote %s (%d:%02d)" % (out, total // 60, total % 60))


if __name__ == "__main__":
    main()
