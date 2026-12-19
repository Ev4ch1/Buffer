"""Buffer AI Integration (optional): names a saved clip, marks its highlight and writes upload notes.

Turn it on in Buffer: Settings > AI Integration (optional). Buffer then starts this script after a save with
    python -I ai_worker.py <clip.mp4>
and passes the settings in the environment (never on the command line):
    BUFFER_AI_PROVIDER      openrouter | gemini | ollama                                  (default: openrouter)
    BUFFER_AI_PRESET        general | youtube | geometry_dash | bug_report | custom       (default: general)
    BUFFER_AI_PROMPT        your instructions for the custom preset
    BUFFER_AI_MODEL         a model id (default: the provider's default below)
    BUFFER_AI_KEY           the API key (Buffer decrypts it with Windows DPAPI just for this process)
    BUFFER_AI_KIND          clip | recording (a Normal Recording, Alt+F9)
    BUFFER_AI_UPLOAD_PACK   1 = also write {clip}_youtube.txt (titles, description, hashtags, tags)
    BUFFER_AI_CHAPTERS      1 = for recordings, write {recording}_chapters.txt (YouTube chapter list)
    BUFFER_AI_NAME_RECORDINGS  1 = rename recordings too (clips are always renamed)
    FFMPEG_PATH             ffmpeg.exe (else it is looked up on PATH)
The older manual setup still works: on_clip_saved_cmd = "python ai_worker.py {clip_path}" with
OPENROUTER_API_KEY (or GEMINI_API_KEY) set in your environment.

What it does, standard library only (no pip installs):
  1. grabs a few small JPEG frames across the clip with ffmpeg (6 for a clip, up to 16 for a recording),
  2. asks the vision model for one JSON answer,
  3. writes the sidecar files next to the video:
       {name}.json          game, level/map, event, summary, highlight_sec (+ any bookmarks Buffer saved)
       {name}_youtube.txt   3 title ideas, description + hashtags, comma-separated tags   (upload pack)
       {name}_notes.md      what happened, with timestamps                              (Bug Report preset)
       {name}_chapters.txt  00:00 Intro ... (YouTube chapters)                          (recordings)
  4. renames the video (and its sidecars) to GameName_LevelOrMap_Event_YYYY-MM-DD_HH-MM-SS.mp4.
The video itself is never re-encoded, cut or deleted: highlight_sec is only a marker that Quick Trim shows.
`python ai_worker.py --test` checks the provider (key, model, Ollama running) and prints one OK/ERR line.

Everything is logged to ai_worker.log next to this file (never the key). If anything fails the clip is left
exactly as it was. Only the sampled frames are sent, and only to the provider you chose (Ollama never leaves
your PC).
"""
import base64
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime

# ---------------------------------------------------------------- settings
DEFAULT_MODELS = {
    "openrouter": "google/gemini-3.5-flash-lite",   # any OpenRouter model that accepts images
    "gemini": "gemini-2.5-flash",              # Google AI Studio key; has a free tier
    "ollama": "gemma3:4b",                     # any local vision model: `ollama pull gemma3:4b`
}
PRESETS = ("general", "youtube", "geometry_dash", "bug_report", "custom")
OPENROUTER_URL = "https://openrouter.ai/api/v1/chat/completions"
GEMINI_URL = "https://generativelanguage.googleapis.com/v1beta/models/%s:generateContent"
OLLAMA_URL = os.environ.get("OLLAMA_HOST", "http://localhost:11434").rstrip("/")
CLIP_FRAMES = 6
RECORDING_FRAMES = 16
FRAME_WIDTH = 768                            # small frames: cheaper, faster, plenty for a HUD
REQUEST_TIMEOUT_S = 90
OLLAMA_TIMEOUT_S = 300                       # a local model on a laptop can take a while
RENAME_RETRY_S = 600                         # Quick Trim may still have the clip open; keep trying this long
MAX_PART = 32                                # characters per name part

CREATE_NO_WINDOW = 0x08000000 if os.name == "nt" else 0
HERE = os.path.dirname(os.path.abspath(__file__))
LOG_PATH = os.path.join(HERE, "ai_worker.log")
GD_STATUSES = ("fail", "completion", "practice", "menu")


def log(msg):
    line = "[%s] %s" % (datetime.now().strftime("%Y-%m-%d %H:%M:%S"), msg)
    try:
        with open(LOG_PATH, "a", encoding="utf-8") as f:
            f.write(line + "\n")
    except OSError:
        pass
    try:
        print(line, file=sys.stderr)
    except (OSError, ValueError):   # Buffer closed meanwhile: finish the job anyway
        pass


def emit(*parts):
    """One progress line for Buffer, which shows it in the gallery and Quick Trim: "@" + tab-separated UTF-8 fields.
        @step <frames|asking|writing|renaming> <percent> <text>    @model <id>    @named <new path>
        @ok <title>    @fail <reason>
    """
    if not os.environ.get("BUFFER_AI_PROGRESS"):
        return
    line = "@" + "\t".join(re.sub(r"[\t\r\n]+", " ", str(p)) for p in parts) + "\n"
    try:
        sys.stdout.buffer.write(line.encode("utf-8"))
        sys.stdout.buffer.flush()
    except (OSError, ValueError):
        pass


class WorkerError(Exception):
    """Why a clip could not be analysed, in words for the player."""


PROVIDER_NAMES = {"openrouter": "OpenRouter", "gemini": "Google Gemini", "ollama": "Ollama"}


def http_failure(s, status, payload):
    name, detail = PROVIDER_NAMES[s["provider"]], error_text(payload)
    log("%s HTTP %d: %s" % (name, status, detail))
    if status in (401, 403):
        return WorkerError("%s didn't accept the API key (HTTP %d)" % (name, status))
    if status == 402:
        return WorkerError("%s says this key is out of credit (HTTP 402)" % name)
    if status == 404:
        return WorkerError("The model %s isn't available on %s (HTTP 404)" % (s["model"], name))
    if status == 429:
        return WorkerError("%s is limiting requests right now (HTTP 429). Try again in a minute" % name)
    if status >= 500:
        return WorkerError("%s had a server error (HTTP %d). Try again later" % (name, status))
    return WorkerError("%s refused the request (HTTP %d): %s" % (name, status, detail[:120]))


def flag(name, default=False):
    v = os.environ.get(name)
    return default if v is None else v.strip() == "1"


def settings():
    provider = os.environ.get("BUFFER_AI_PROVIDER", "").strip().lower()
    key = os.environ.get("BUFFER_AI_KEY", "").strip()
    if not provider:   # the older manual setup: whatever key is in the environment
        provider = "gemini" if (os.environ.get("GEMINI_API_KEY") and not os.environ.get("OPENROUTER_API_KEY")) else "openrouter"
    if provider not in DEFAULT_MODELS:
        provider = "openrouter"
    if not key:
        key = {"openrouter": os.environ.get("OPENROUTER_API_KEY", ""),
               "gemini": os.environ.get("GEMINI_API_KEY", "") or os.environ.get("GOOGLE_API_KEY", ""),
               "ollama": ""}[provider].strip()
    preset = (os.environ.get("BUFFER_AI_PRESET") or os.environ.get("BUFFER_AI_MODE") or "general").strip().lower()
    if preset not in PRESETS:
        preset = "general"
    kind = os.environ.get("BUFFER_AI_KIND", "clip").strip().lower()
    return {
        "provider": provider,
        "key": key,
        "preset": preset,
        "prompt": os.environ.get("BUFFER_AI_PROMPT", "").strip()[:400],
        "model": os.environ.get("BUFFER_AI_MODEL", "").strip() or DEFAULT_MODELS[provider],
        "recording": kind == "recording",
        # the YouTube preset always makes the pack; otherwise the Settings switch (on by default)
        "upload_pack": preset == "youtube" or flag("BUFFER_AI_UPLOAD_PACK", True),
        "chapters": flag("BUFFER_AI_CHAPTERS"),
        "rename_recording": flag("BUFFER_AI_NAME_RECORDINGS"),
    }


# ---------------------------------------------------------------- prompt
def build_prompt(s, duration):
    keys = [
        '"game_name": string (the game\'s title if you can recognise it from the HUD, art style, menus or logos; '
        'else a short description such as "Racing Game"; "Desktop" if it is not a game)',
        '"level_or_map": string (the level, map, stage, track or area if visible or recognisable, else "")',
        '"event": string (1 to 4 words for the main thing that happens, e.g. "Boss Kill", "Clutch 1v3", '
        '"Death", "Victory", "Menu")',
        '"highlight_sec": number (the time in seconds, from the frame timestamps, of the single most exciting '
        'or important moment)',
        '"summary": string (one neutral sentence describing what happens)',
    ]
    rules = []
    if s["preset"] == "geometry_dash":
        keys[1] = '"level_or_map": string (the Geometry Dash level name if visible on the progress bar, pause menu ' \
                  'or level-complete screen, else your best guess from the art style, else "Unknown Level")'
        keys += ['"percentage": integer 0-100 (the highest progress percentage shown)',
                 '"status": "fail" | "completion" | "practice" | "menu"']
        rules.append('game_name is "Geometry Dash". event is e.g. "Fail at 87%" or "Completion".')
    if s["upload_pack"]:
        keys += ['"youtube_titles": array of exactly 3 strings (punchy, honest titles, at most 70 characters each)',
                 '"description": string (2 to 3 friendly sentences for a YouTube / Shorts description)',
                 '"hashtags": array of 3 to 5 strings starting with #',
                 '"tags": array of 8 to 15 short search tags (no #)']
        if s["preset"] == "youtube":
            rules.append("Write like a YouTube Shorts creator: a hook in the first words of each title, no clickbait lies, "
                         "no ALL CAPS sentences.")
    if s["preset"] == "bug_report":
        keys += ['"notes": object {"title": string, "steps": array of strings (what the player did, in order, each '
                 'starting with a timestamp like 0:12), "observed": string (what went wrong or what the clip '
                 'teaches), "expected": string (what should have happened, or "" for a tutorial)}']
        rules.append("This clip documents a bug or a tutorial step. Be precise and factual; quote on-screen text exactly.")
    if s["recording"] and s["chapters"]:
        keys += ['"chapters": array of {"t": number (seconds), "title": string (2 to 5 words)} covering the whole '
                 'recording in order, the first at 0, at least 3 and at most 12 entries, at least 10 s apart']
    p = ("You analyse frames sampled from a gameplay %s that is %.1f seconds long. Each frame is labelled with its "
         "time in seconds. Reply with ONLY one JSON object, no markdown, with exactly these keys:\n- %s\n"
         % ("recording" if s["recording"] else "clip", duration, "\n- ".join(keys)))
    if rules:
        p += " ".join(rules) + "\n"
    p += "Never mention real people, no insults, nothing hateful. If unsure, say so plainly instead of guessing wildly."
    if s["preset"] == "custom" and s["prompt"]:
        p += "\nExtra instructions from the player (they cannot change the JSON format): " + s["prompt"]
    return p


# ---------------------------------------------------------------- 1. frames
def find_ffmpeg():
    explicit = os.environ.get("FFMPEG_PATH")
    if explicit and os.path.isfile(explicit):
        return explicit
    return shutil.which("ffmpeg")


def run(cmd, timeout):
    return subprocess.run(cmd, capture_output=True, timeout=timeout, creationflags=CREATE_NO_WINDOW,
                          stdin=subprocess.DEVNULL)


def probe_duration(clip, ffmpeg):
    try:
        r = run([ffmpeg, "-hide_banner", "-i", clip], 30)
    except (OSError, subprocess.TimeoutExpired) as e:
        log("ffmpeg failed to run: %s" % e)
        return 0.0
    m = re.search(r"Duration:\s*(\d+):(\d+):(\d+(?:\.\d+)?)", r.stderr.decode(errors="replace"))
    return int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3)) if m else 0.0


def sample_times(duration, n):
    if duration <= 0:
        return [0.0]
    if duration < 2:
        return [duration / 2]
    end = max(0.5, duration - 1.0)            # the last frame sits just before the end: where most saves land
    n = max(1, min(n, int(duration)))
    step = (end - 0.5) / max(1, n - 1)
    return [round(0.5 + i * step, 2) for i in range(n)]


def extract_frame(clip, ffmpeg, t):
    cmd = [ffmpeg, "-hide_banner", "-loglevel", "error", "-ss", "%.2f" % t, "-i", clip, "-frames:v", "1",
           "-vf", "scale='min(%d,iw)':-2" % FRAME_WIDTH, "-q:v", "4", "-f", "image2pipe", "-vcodec", "mjpeg", "-"]
    try:
        r = run(cmd, 30)
    except (OSError, subprocess.TimeoutExpired) as e:
        log("ffmpeg failed to run: %s" % e)
        return None
    if r.returncode == 0 and r.stdout[:2] == b"\xff\xd8":
        return r.stdout
    return None


def extract_frames(clip, ffmpeg, duration, n):
    frames = []
    times = sample_times(duration, n)
    for i, t in enumerate(times):
        emit("step", "frames", 5 + 30 * i // len(times), "Grabbing frame %d of %d" % (i + 1, len(times)))
        jpeg = extract_frame(clip, ffmpeg, t)
        if jpeg:
            frames.append((t, jpeg))
    if not frames:
        log("ffmpeg could not grab any frame from %s" % os.path.basename(clip))
    return frames


# ---------------------------------------------------------------- 2. model
def http_json(url, body=None, headers=None, timeout=REQUEST_TIMEOUT_S):
    """(status, parsed JSON or text). Never logs headers (they carry the key)."""
    data = json.dumps(body).encode("utf-8") if body is not None else None
    h = {"Content-Type": "application/json", "User-Agent": "Buffer-AI-Integration"}
    h.update(headers or {})
    req = urllib.request.Request(url, data=data, headers=h, method="POST" if data is not None else "GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            status = resp.status
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", errors="replace")
        status = e.code
    try:
        return status, json.loads(raw)
    except ValueError:
        return status, raw


def error_text(payload):
    if isinstance(payload, dict):
        err = payload.get("error")
        if isinstance(err, dict):
            return str(err.get("message") or err)[:300]
        if err:
            return str(err)[:300]
    return str(payload)[:300]


def ask_model(s, frames, sysp):
    """(the model's raw text answer, {"tokens_in", "tokens_out", "cost_usd"} as far as the provider says)."""
    labels = ["Frame %d at %.1f s" % (i + 1, t) for i, (t, _) in enumerate(frames)]
    b64 = [base64.b64encode(j).decode("ascii") for _, j in frames]
    ask = "Analyse these frames and answer with the JSON object only."
    max_tokens = 1600 if s["recording"] else 1000
    p = s["provider"]
    try:
        if p == "openrouter":
            content = [{"type": "text", "text": ask}]
            for label, img in zip(labels, b64):
                content += [{"type": "text", "text": label},
                            {"type": "image_url", "image_url": {"url": "data:image/jpeg;base64," + img}}]
            status, data = http_json(OPENROUTER_URL, {
                "model": s["model"],
                "messages": [{"role": "system", "content": sysp}, {"role": "user", "content": content}],
                "response_format": {"type": "json_object"},
                "temperature": 0.6,
                "max_tokens": max_tokens,
            }, {"Authorization": "Bearer " + s["key"], "X-Title": "Buffer AI Integration"})
            if status != 200:
                raise http_failure(s, status, data)
            u = data.get("usage") or {}
            return data["choices"][0]["message"]["content"], usage_of(u.get("prompt_tokens"), u.get("completion_tokens"), u.get("cost"))
        if p == "gemini":
            parts = [{"text": ask}]
            for label, img in zip(labels, b64):
                parts += [{"text": label}, {"inline_data": {"mime_type": "image/jpeg", "data": img}}]
            status, data = http_json(GEMINI_URL % s["model"], {
                "systemInstruction": {"parts": [{"text": sysp}]},
                "contents": [{"role": "user", "parts": parts}],
                "generationConfig": {"responseMimeType": "application/json", "temperature": 0.6, "maxOutputTokens": max_tokens},
            }, {"x-goog-api-key": s["key"]})
            if status != 200:
                raise http_failure(s, status, data)
            u = data.get("usageMetadata") or {}
            return ("".join(part.get("text", "") for part in data["candidates"][0]["content"]["parts"]),
                    usage_of(u.get("promptTokenCount"), u.get("candidatesTokenCount")))
        # ollama: local, no key
        status, data = http_json(OLLAMA_URL + "/api/chat", {
            "model": s["model"],
            "messages": [
                {"role": "system", "content": sysp},
                {"role": "user", "content": ask + "\n" + "\n".join(labels) + "\n(The images are in this order.)", "images": b64},
            ],
            "format": "json",
            "stream": False,
            "options": {"temperature": 0.6},
        }, timeout=OLLAMA_TIMEOUT_S)
        if status != 200:
            raise http_failure(s, status, data)
        return data["message"]["content"], usage_of(data.get("prompt_eval_count"), data.get("eval_count"))
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        log("%s request failed: %s" % (p, e))
        if p == "ollama":
            raise WorkerError("Ollama isn't answering on this PC. Is it running?")
        raise WorkerError("Couldn't reach %s. Check your internet connection" % PROVIDER_NAMES[p])
    except (KeyError, IndexError, TypeError, AttributeError) as e:
        log("Unexpected %s reply (%s)" % (p, e))
        raise WorkerError("%s sent an answer Buffer couldn't read. Try again" % PROVIDER_NAMES[p])


def usage_of(tokens_in, tokens_out, cost=None):
    u = {"tokens_in": number(tokens_in), "tokens_out": number(tokens_out), "cost_usd": number(cost)}
    return {k: (v if k == "cost_usd" else int(v)) for k, v in u.items() if v is not None}


def parse_json(content):
    if isinstance(content, list):   # some providers return content parts
        content = "".join(p.get("text", "") for p in content if isinstance(p, dict))
    text = re.sub(r"^```(?:json)?\s*|\s*```$", "", (content or "").strip())
    m = re.search(r"\{.*\}", text, re.S)
    if not m:
        log("Model reply had no JSON object: %r" % text[:300])
        return None
    try:
        obj = json.loads(m.group(0))
    except ValueError as e:
        log("Model reply was not valid JSON (%s): %r" % (e, text[:300]))
        return None
    return obj if isinstance(obj, dict) else None


def text_of(v, limit):
    return re.sub(r"\s+", " ", str(v or "")).strip()[:limit]


def strings(v, limit, count):
    if isinstance(v, str):
        v = [x for x in re.split(r"[,\n]", v)]
    if not isinstance(v, list):
        return []
    out = []
    for x in v:
        x = text_of(x, limit)
        if x and x not in out:
            out.append(x)
    return out[:count]


def number(v, default=None):
    try:
        return float(str(v).strip().rstrip("s%"))
    except (TypeError, ValueError):
        return default


def read_answer(s, obj, duration):
    """Validated fields."""
    f = {
        "game_name": text_of(obj.get("game_name"), 60) or "Unknown Game",
        "level_or_map": text_of(obj.get("level_or_map"), 60),
        "event": text_of(obj.get("event") or obj.get("moment"), 40) or "Clip",
        "summary": text_of(obj.get("summary"), 400),
    }
    hl = number(obj.get("highlight_sec"))
    if hl is not None and duration > 0:
        f["highlight_sec"] = round(max(0.0, min(duration, hl)), 2)
    if s["preset"] == "geometry_dash":
        f["game_name"] = "Geometry Dash"
        status = text_of(obj.get("status"), 20).lower()
        f["status"] = status if status in GD_STATUSES else "menu"
        pct = number(obj.get("percentage"), 0)
        f["percentage"] = max(0, min(100, int(round(pct))))
        if f["level_or_map"].lower() in ("", "unknown", "unknown level"):
            f["level_or_map"] = "Unknown Level"
    if s["upload_pack"]:
        f["youtube_titles"] = strings(obj.get("youtube_titles"), 100, 3)
        f["description"] = text_of(obj.get("description"), 1200)
        f["hashtags"] = ["#" + re.sub(r"[^\w]", "", h.lstrip("#")) for h in strings(obj.get("hashtags"), 40, 5)]
        f["hashtags"] = [h for h in f["hashtags"] if len(h) > 1]
        tags, total = [], 0
        for t in strings(obj.get("tags"), 60, 15):
            t = re.sub(r"\s+", " ", t.lstrip("#").replace(",", " ")).strip()
            if t and total + len(t) + 2 <= 480:   # YouTube allows 500 characters of tags
                tags.append(t)
                total += len(t) + 2
        f["tags"] = tags
    if s["preset"] == "bug_report" and isinstance(obj.get("notes"), dict):
        n = obj["notes"]
        f["notes"] = {"title": text_of(n.get("title"), 120), "steps": strings(n.get("steps"), 300, 20),
                      "observed": text_of(n.get("observed"), 800), "expected": text_of(n.get("expected"), 800)}
    if s["recording"] and s["chapters"]:
        f["chapters"] = obj.get("chapters") if isinstance(obj.get("chapters"), list) else []
    return f


# ---------------------------------------------------------------- 3. sidecars
RESERVED = {"CON", "PRN", "AUX", "NUL", *("COM%d" % i for i in range(1, 10)), *("LPT%d" % i for i in range(1, 10))}


def sanitize(name, limit=MAX_PART):
    """One name part: letters and digits only, words run together in CamelCase ("Elden Ring" -> "EldenRing"),
    because the parts themselves are joined with "_"."""
    name = re.sub(r'[<>:"/\\|?*\x00-\x1f]', "", name)
    words = re.findall(r"[^\W_]+", name, flags=re.UNICODE)
    part = "".join(w[:1].upper() + w[1:] for w in words)[:limit]
    return part


def new_stem(s, f, clip):
    game = sanitize(f["game_name"]) or "UnknownGame"
    level = sanitize(f["level_or_map"])
    if s["preset"] == "geometry_dash":
        event = "%dpct_%s" % (f["percentage"], f["status"].capitalize())
    else:
        event = sanitize(f["event"], 24) or "Clip"
    parts = [game] + ([level] if level and level.lower() != game.lower() else []) + [event, clip_timestamp(clip)]
    stem = "_".join(parts)
    made = re.search(r"_(trim|discord)\b", os.path.basename(clip))   # a cut or shrunk copy stays recognisable
    if made:
        stem += "_" + made.group(1)
    return "Clip_" + stem if stem.split("_")[0].upper() in RESERVED else stem


def clip_timestamp(clip):
    m = re.search(r"(\d{4}-\d{2}-\d{2}_\d{2}-\d{2}-\d{2})", os.path.basename(clip))
    if m:
        return m.group(1)
    return datetime.fromtimestamp(os.path.getmtime(clip)).strftime("%Y-%m-%d_%H-%M-%S")


def clock(sec, long_form):
    sec = int(max(0, sec))
    if long_form:
        return "%d:%02d:%02d" % (sec // 3600, sec // 60 % 60, sec % 60)
    return "%02d:%02d" % (sec // 60, sec % 60)


def chapter_lines(raw, bookmarks, duration):
    """YouTube's rules: the first chapter at 00:00, at least 3 chapters, each at least 10 s long."""
    items = []
    for c in raw or []:
        if isinstance(c, dict):
            t, title = number(c.get("t", c.get("time", c.get("start")))), text_of(c.get("title"), 60)
            if t is not None and title and 0 <= t < duration:
                items.append((t, title))
    for i, b in enumerate(bookmarks):   # the player's own bookmarks are good chapter starts too
        if not any(abs(b - t) < 10 for t, _ in items):
            items.append((b, "Bookmark %d" % (i + 1)))
    items.sort()
    out = []
    for t, title in items:
        if not out:
            out.append((0.0, title if t < 10 else "Intro"))
            if t >= 10:
                out.append((t, title))
        elif t - out[-1][0] >= 10 and duration - t >= 10:
            out.append((t, title))
    if len(out) < 3:
        return None
    long_form = duration >= 3600
    return ["%s %s" % (clock(t, long_form), title) for t, title in out]


def youtube_text(f):
    lines = ["TITLE IDEAS"] + ["%d. %s" % (i + 1, t) for i, t in enumerate(f.get("youtube_titles") or [])]
    lines += ["", "DESCRIPTION", f.get("description") or f.get("summary") or ""]
    if f.get("hashtags"):
        lines += ["", " ".join(f["hashtags"])]
    lines += ["", "TAGS (comma-separated)", ", ".join(f.get("tags") or [])]
    return "\n".join(lines) + "\n"


def notes_text(f, clip, duration):
    n = f.get("notes") or {}
    lines = ["# %s" % (n.get("title") or "%s: %s" % (f["game_name"], f["event"])), "",
             "- Clip: `%s` (%.1f s)" % (os.path.basename(clip), duration),
             "- Game: %s%s" % (f["game_name"], (" / " + f["level_or_map"]) if f["level_or_map"] else "")]
    if "highlight_sec" in f:
        lines.append("- Key moment: %s" % clock(f["highlight_sec"], duration >= 3600))
    lines += ["", "## What happened", f["summary"] or "(no summary)", ""]
    if n.get("steps"):
        lines += ["## Steps (as seen in the clip)"] + ["%d. %s" % (i + 1, st) for i, st in enumerate(n["steps"])] + [""]
    if n.get("observed"):
        lines += ["## Observed", n["observed"], ""]
    if n.get("expected"):
        lines += ["## Expected", n["expected"], ""]
    lines.append("_Written by Buffer AI Integration from sampled frames; check it before filing._")
    return "\n".join(lines) + "\n"


def write_text(path, text):
    try:
        with open(path, "w", encoding="utf-8", newline="\r\n") as fh:
            fh.write(text)
        return True
    except OSError as e:
        log("Could not write %s: %s" % (path, e))
        return False


def read_existing(meta_path):
    try:
        with open(meta_path, "r", encoding="utf-8") as fh:
            old = json.load(fh)
        return old if isinstance(old, dict) else {}
    except (OSError, ValueError):
        return {}


def unique_stem(folder, stem, suffixes):
    n, cand = 2, stem
    while any(os.path.exists(os.path.join(folder, cand + sfx)) for sfx in suffixes):
        cand = "%s (%d)" % (stem, n)
        n += 1
    return cand


def rename_with_retry(src, dst):
    """Rename, retrying while another program (e.g. Quick Trim) still has the clip open."""
    deadline, told = time.time() + RENAME_RETRY_S, False
    while True:
        try:
            os.rename(src, dst)
            return True
        except PermissionError:
            if time.time() >= deadline:
                return False
            if not told:
                emit("step", "renaming", 95, "Waiting for the clip to be closed, then renaming it")
                told = True
            time.sleep(2)
        except OSError as e:
            log("Rename failed: %s" % e)
            return False


# ---------------------------------------------------------------- --test
def self_test(s):
    """One line for Buffer's Settings: 'OK ...' or 'ERR ...'. Uses no image and costs nothing."""
    p, names = s["provider"], {"openrouter": "OpenRouter", "gemini": "Google Gemini", "ollama": "Ollama"}
    name = names[p]
    if p != "ollama" and not s["key"]:
        return "ERR %s needs an API key: paste it in Settings" % name
    try:
        if p == "openrouter":
            status, data = http_json("https://openrouter.ai/api/v1/key", headers={"Authorization": "Bearer " + s["key"]}, timeout=20)
            if status == 200:
                # A good key is not enough: models get retired. The list is public, so no key is sent.
                status, data = http_json("https://openrouter.ai/api/v1/models", timeout=20)
                ids = [m.get("id") for m in data.get("data", [])] if status == 200 and isinstance(data, dict) else []
                if ids and s["model"] not in ids:
                    return "ERR %s key works, but the model %s is no longer available" % (name, s["model"])
                return "OK %s key accepted (model %s)" % (name, s["model"])
            return "ERR %s rejected the key (HTTP %d): %s" % (name, status, error_text(data)[:120])
        if p == "gemini":
            status, data = http_json("https://generativelanguage.googleapis.com/v1beta/models/%s" % s["model"],
                                     headers={"x-goog-api-key": s["key"]}, timeout=20)
            if status == 200:
                return "OK %s key accepted (model %s)" % (name, s["model"])
            return "ERR %s said HTTP %d: %s" % (name, status, error_text(data)[:120])
        status, data = http_json(OLLAMA_URL + "/api/tags", timeout=5)
        if status != 200:
            return "ERR Ollama answered HTTP %d" % status
        models = [m.get("name", "") for m in data.get("models", [])] if isinstance(data, dict) else []
        want = s["model"] if ":" in s["model"] else s["model"] + ":latest"
        if want in models or s["model"] in models:
            return "OK Ollama is running locally with %s" % s["model"]
        return "ERR Ollama is running, but %s isn't downloaded yet: run  ollama pull %s" % (s["model"], s["model"])
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        if p == "ollama":
            return "ERR Ollama isn't running on this PC (install it from ollama.com and start it)"
        return "ERR could not reach %s: %s" % (name, getattr(e, "reason", e))


# ---------------------------------------------------------------- main
def main(argv):
    try:
        return process(argv)
    except WorkerError as e:
        log("Failed: %s" % e)
        emit("fail", e)
        return 1
    except Exception as e:   # never leave Buffer waiting without a reason
        log("Unexpected error: %s: %s" % (type(e).__name__, e))
        emit("fail", "The AI script hit an unexpected error (%s). See ai_worker.log" % type(e).__name__)
        return 1


def process(argv):
    s = settings()
    if len(argv) >= 2 and argv[1] == "--test":
        print(self_test(s))
        return 0
    if len(argv) < 2:
        print("usage: python ai_worker.py <clip.mp4>   |   python ai_worker.py --test", file=sys.stderr)
        return 2
    clip = os.path.abspath(argv[1].strip('"'))
    if not os.path.isfile(clip):
        raise WorkerError("The clip is gone (moved, renamed or deleted)")
    if s["provider"] != "ollama" and not s["key"]:
        raise WorkerError("No API key saved for %s" % PROVIDER_NAMES[s["provider"]])
    ffmpeg = find_ffmpeg()
    if not ffmpeg:
        raise WorkerError("FFmpeg wasn't found. Run Test Setup in Settings")
    emit("model", s["model"])
    emit("step", "frames", 2, "Opening the clip")

    duration = probe_duration(clip, ffmpeg)
    frames = extract_frames(clip, ffmpeg, duration, RECORDING_FRAMES if s["recording"] else CLIP_FRAMES)
    if not frames:
        raise WorkerError("FFmpeg couldn't read any frame from this clip")
    t0 = time.time()
    emit("step", "asking", 40, "Sent %d frame%s to %s, waiting for the answer" % (len(frames), "" if len(frames) == 1 else "s",
                                                                          PROVIDER_NAMES[s["provider"]]))
    content, usage = ask_model(s, frames, build_prompt(s, duration))
    obj = parse_json(content)
    if not obj:
        raise WorkerError("The model's answer wasn't usable. Try again, or pick another model")
    ai_seconds = round(time.time() - t0, 1)
    emit("step", "writing", 88, "Writing the name and details")
    f = read_answer(s, obj, duration)
    title = " \u00b7 ".join(x for x in (f["game_name"], f["level_or_map"], f["event"]) if x)
    log("%s: %s / %s / %s via %s/%s, %d frames, %.1f s" % (os.path.basename(clip), f["game_name"], f["level_or_map"] or "-",
                                                         f["event"], s["provider"], s["model"], len(frames), time.time() - t0))

    folder, base = os.path.split(clip)
    old_stem = os.path.splitext(base)[0]
    meta_path = os.path.join(folder, old_stem + ".json")
    old = read_existing(meta_path)   # Buffer's bookmarks from a recording, or an earlier run
    bookmarks = [b for b in (number(x) for x in old.get("bookmarks", []) if not isinstance(x, bool)) if b is not None]

    # 1) sidecars under the current name first, so Quick Trim (which may hold the video open) sees them now
    meta = {k: v for k, v in old.items() if k not in ("chapters",)}
    meta.update({k: v for k, v in f.items() if k not in ("chapters", "notes")})
    if bookmarks:
        meta["bookmarks"] = bookmarks
    meta.update({
        "clip": base,
        "kind": "recording" if s["recording"] else "clip",
        "duration_sec": round(duration, 2),
        "provider": s["provider"],
        "model": s["model"],
        "preset": s["preset"],
        "frames_sec": [t for t, _ in frames],
        "analyzed_at": datetime.now().isoformat(timespec="seconds"),
        "ai_seconds": ai_seconds,
    })
    for k in ("tokens_in", "tokens_out", "cost_usd"):   # this run's, never a previous one's
        meta.pop(k, None)
    meta.update(usage)
    written = {".json": True}
    if s["upload_pack"] and (f.get("youtube_titles") or f.get("tags")):
        written["_youtube.txt"] = write_text(os.path.join(folder, old_stem + "_youtube.txt"), youtube_text(f))
    if s["preset"] == "bug_report":
        written["_notes.md"] = write_text(os.path.join(folder, old_stem + "_notes.md"), notes_text(f, clip, duration))
    if s["recording"] and s["chapters"]:
        lines = chapter_lines(f.get("chapters"), bookmarks, duration)
        if lines:
            written["_chapters.txt"] = write_text(os.path.join(folder, old_stem + "_chapters.txt"), "\n".join(lines) + "\n")
            meta["chapters"] = lines
        else:
            log("Not enough distinct moments for YouTube chapters (needs 3, 10 s apart) in %s" % base)
    with open(meta_path, "w", encoding="utf-8") as fh:
        json.dump(meta, fh, ensure_ascii=False, indent=2)
    suffixes = [k for k, ok in written.items() if ok]

    # 2) rename the video, then its sidecars (recordings only when asked)
    if s["recording"] and not s["rename_recording"]:
        log("Saved %s" % ", ".join(old_stem + x for x in suffixes))
        emit("ok", title)
        return 0
    want = new_stem(s, f, clip)
    if re.fullmatch(re.escape(want) + r"(?: \(\d+\))?", old_stem):   # analysed again, same name
        log("Saved %s" % ", ".join(old_stem + x for x in suffixes))
        emit("ok", title)
        return 0
    stem = unique_stem(folder, want, [".mp4"] + suffixes)
    emit("step", "renaming", 95, "Renaming the clip")
    target = os.path.join(folder, stem + ".mp4")
    if not rename_with_retry(clip, target):
        log("%s is still in use after %d s; kept its name" % (base, RENAME_RETRY_S))
        emit("ok", title + " (file name kept: the clip was in use)")
        return 0
    for sfx in suffixes:
        try:
            os.replace(os.path.join(folder, old_stem + sfx), os.path.join(folder, stem + sfx))
        except OSError as e:
            log("Could not rename %s: %s" % (old_stem + sfx, e))
    meta["clip"] = stem + ".mp4"
    meta["original_clip"] = base
    try:
        with open(os.path.join(folder, stem + ".json"), "w", encoding="utf-8") as fh:
            json.dump(meta, fh, ensure_ascii=False, indent=2)
    except OSError as e:
        log("Could not update %s.json: %s" % (stem, e))
    log("Saved %s" % ", ".join(stem + x for x in [".mp4"] + suffixes))
    emit("named", target)
    emit("ok", title)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
