# LAPSE - Language-Agnostic subtitle synchronization engine
# Copyright (C) 2026 Rasmus Stisen Jensen (rs-jensen)
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program. If not, see <https://www.gnu.org/licenses/>.

import json
import os
import re
import queue
import signal
import sqlite3
import subprocess
import threading
import time
import translate
import web
from watchdog.observers import Observer
from watchdog.observers.polling import PollingObserver
from watchdog.events import FileSystemEventHandler

DB_PATH        = os.environ.get("DB_PATH", "lapse.db")
MEDIA_ROOT     = os.environ.get("MEDIA_ROOT", "/media")
LAPSE          = os.environ.get("LAPSE_BIN", "./lapse")
MODE           = os.environ.get("MODE", "auto")
PENALTY        = os.environ.get("PENALTY", "6")
SCAN_INTERVAL  = int(os.environ.get("SCAN_INTERVAL", "900"))
MIN_CONFIDENCE = float(os.environ.get("MIN_CONFIDENCE", "0"))
MAX_ATTEMPTS   = int(os.environ.get("MAX_ATTEMPTS", "3"))
TIMEOUT        = int(os.environ.get("TIMEOUT", "1800"))
POLLING        = os.environ.get("POLLING", "0") == "1"
OUTPUT_SUFFIX  = os.environ.get("OUTPUT_SUFFIX", "").strip()
CACHE_DAYS     = int(os.environ.get("CACHE_DAYS", "30"))
CACHE_DIR      = os.environ.get("LAPSE_CACHE") or os.path.join(os.path.dirname(DB_PATH) or ".", "cache")
WEB            = os.environ.get("WEB", "1") == "1"
WEB_PORT       = int(os.environ.get("WEB_PORT", "8080"))
SCAN           = os.environ.get("SCAN", "1") == "1"

MEDIA_ROOTS = [os.path.normpath(p.strip()) for p in MEDIA_ROOT.split(",") if p.strip()]

SWITCHES = [
    ("NO_BACKUP", "--no-backup"),
    ("NO_SIDECAR", "--no-sidecar"),
    ("NO_EMBEDDED", "--no-embedded"),
    ("NO_CACHE", "--no-cache"),
    ("FULL_SCAN", "--full-scan"),
    ("FORCE", "--force"),
    ("STRICT", "--strict"),
    ("DRY_RUN", "--dry-run"),
]

VALUES = [
    ("CONFIDENCE", "--confidence"),
    ("AUDIO_TRACK", "--audio-track"),
    ("SUB_TRACK", "--sub-track"),
    ("FPS", "--fps"),
    ("SNAP", "--snap"),
    ("ENCODING", "--encoding"),
    ("MIN_SHIFT", "--min-shift"),
    ("WHISPER", "--whisper"),
]

VIDEO_EXTS = {
    ".mp4", ".mkv", ".avi", ".mov", ".m4v", ".ts", ".m2ts", ".mts", ".webm",
    ".wmv", ".mpg", ".mpeg", ".flv", ".ogv", ".ogm", ".divx", ".vob", ".rmvb", ".3gp",
}

# Everything we know of as a subtitle, not everything the engine can read yet.
# The engine tells us that part at startup and the rest is left alone
SUBTITLE_EXTS = {
    ".srt", ".ass", ".ssa", ".vtt", ".sub", ".idx", ".sup", ".smi", ".sami",
    ".ttml", ".dfxp", ".sbv", ".mpl2", ".lrc", ".stl", ".scc", ".mcc", ".cap", ".xml",
}

ENGINE_FORMATS = {".srt", ".ass", ".ssa", ".vtt"}

SKIP_DIRS = {"@eaDir", "#recycle", "#snapshot", "lost+found", ".Trash", "@Recycle"}

jobs = queue.Queue()
running = True
ENGINE = {}
EXCLUDED = []

engine = None
# reentrant, the signal handler may land while the main thread holds it
engine_lock = threading.RLock()


def force(child):
    if child.poll() is None:
        child.kill()


def halt():
    with engine_lock:
        child = engine
    if child:
        child.terminate()
        threading.Timer(5, force, [child]).start()


def engine_defaults():
    options = {"mode": MODE, "penalty": PENALTY, "suffix": OUTPUT_SUFFIX}
    for name, option in SWITCHES:
        options[name.lower()] = os.environ.get(name, "0") == "1"
    for name, option in VALUES:
        options[name.lower()] = os.environ.get(name, "").strip()
    return options


def changed_in_web(conn):
    changed = setting(conn, "engine_changed", None)
    if changed is not None:
        return json.loads(changed)
    defaults = engine_defaults()
    return {key: value for key, value in json.loads(setting(conn, "engine", "{}")).items()
            if key in defaults and defaults[key] != value}


def engine_options(conn):
    options = engine_defaults()
    options.update(changed_in_web(conn))
    return options


def save_engine(conn, options):
    changed = changed_in_web(conn)
    conn.execute("INSERT OR REPLACE INTO settings (key, value) VALUES ('engine_changed', ?)",
                 (json.dumps(changed),))
    conn.execute("INSERT OR REPLACE INTO settings (key, value) VALUES ('engine', ?)",
                 (json.dumps(options),))
    conn.commit()


def restorable():
    return MIN_CONFIDENCE > 0 and not ENGINE.get("suffix")


def engine_flags():
    flags = []
    for name, option in SWITCHES:
        if ENGINE.get(name.lower()):
            flags.append(option)
    for name, option in VALUES:
        value = str(ENGINE.get(name.lower()) or "").strip()
        if value:
            flags += [option, value]
    return flags


def prune_cache():
    if CACHE_DAYS <= 0:
        return
    cutoff = time.time() - CACHE_DAYS * 86400
    removed = 0
    for name in os.listdir(CACHE_DIR):
        path = os.path.join(CACHE_DIR, name)
        try:
            if os.path.getmtime(path) < cutoff:
                os.remove(path)
                removed += 1
        except OSError:
            pass
    if removed:
        print("Dropped", removed, "cached scans nobody had asked for in", CACHE_DAYS, "days")


def drop_leftovers(*paths):
    for path in paths:
        if not path:
            continue
        try:
            os.remove(path + ".tmp")
        except OSError:
            pass


def output_for(srt_path):
    suffix = ENGINE.get("suffix") or ""
    if not suffix:
        return None
    base, ext = os.path.splitext(srt_path)
    return base + suffix + ext


# where the engine puts a guess it is not sure of, beside the file it would
# otherwise have written
def unsure_for(srt_path):
    base, ext = os.path.splitext(output_for(srt_path) or srt_path)
    return base + ".lapse-unsure" + ext


def engine_formats():
    try:
        result = subprocess.run([LAPSE, "--formats"], capture_output=True, text=True, timeout=30)
        found = set()
        for word in result.stdout.split():
            if word.startswith("."):
                found.add(word.lower())
        if found:
            return found
        print("Engine did not answer --formats, going with the formats we know about")
    except Exception as e:
        print("Could not ask the engine which formats it reads:", e)
    return ENGINE_FORMATS


def init_db():
    directory = os.path.dirname(DB_PATH)
    if directory:
        os.makedirs(directory, exist_ok=True)

    conn = sqlite3.connect(DB_PATH)
    conn.execute("""
        CREATE TABLE IF NOT EXISTS sync_jobs (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            video_path TEXT NOT NULL,
            srt_path TEXT NOT NULL,
            backup_path TEXT,
            slope REAL,
            intercept_ms REAL,
            offset_ms REAL,
            confidence REAL,
            srt_mtime REAL,
            attempts INTEGER DEFAULT 0,
            status TEXT DEFAULT 'pending',
            created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
        )
    """)
    conn.execute("""
        CREATE UNIQUE INDEX IF NOT EXISTS idx_sync_jobs_video_srt
        ON sync_jobs(video_path, srt_path)
    """)
    for name, kind in [("slope", "REAL"), ("intercept_ms", "REAL"), ("offset_ms", "REAL"),
                        ("confidence", "REAL"), ("srt_mtime", "REAL"), ("attempts", "INTEGER DEFAULT 0")]:
        try:
            conn.execute("ALTER TABLE sync_jobs ADD COLUMN %s %s" % (name, kind))
        except Exception:
            pass
    # after the columns above, a database from 1.0 has no confidence before that
    conn.execute("""
        CREATE INDEX IF NOT EXISTS idx_sync_jobs_status
        ON sync_jobs(status)
    """)
    conn.execute("""
        CREATE INDEX IF NOT EXISTS idx_sync_jobs_created_at
        ON sync_jobs(created_at DESC, id DESC)
    """)
    conn.execute("""
        CREATE INDEX IF NOT EXISTS idx_sync_jobs_confidence
        ON sync_jobs(confidence)
    """)
    conn.execute("""
        CREATE TABLE IF NOT EXISTS settings (
            key TEXT PRIMARY KEY,
            value TEXT
        )
    """)
    conn.execute("""
        CREATE TABLE IF NOT EXISTS video_tracks (
            video_path TEXT PRIMARY KEY,
            tracks INTEGER
        )
    """)
    conn.execute("""
        CREATE TABLE IF NOT EXISTS translations (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            source_path TEXT NOT NULL,
            output_path TEXT NOT NULL,
            language TEXT NOT NULL,
            provider TEXT,
            status TEXT DEFAULT 'pending',
            detail TEXT,
            created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
        )
    """)
    conn.execute("""
        CREATE UNIQUE INDEX IF NOT EXISTS idx_translations_source_language
        ON translations(source_path, language)
    """)
    conn.commit()
    return conn


def setting(conn, key, fallback):
    row = conn.execute("SELECT value FROM settings WHERE key = ?", (key,)).fetchone()
    return row[0] if row else fallback


def paused(conn):
    return setting(conn, "paused", "0") == "1"


def utf8(path):
    try:
        path.encode("utf-8")
        return True
    except UnicodeEncodeError:
        return False


def blocked(path):
    path = os.path.normpath(path)
    for prefix in EXCLUDED:
        prefix = os.path.normpath(prefix)
        if path == prefix or path.startswith(prefix.rstrip(os.sep) + os.sep):
            return True
    return False


# The walk passes hidden folders by, so one the watcher names has to be as well
def hidden(path):
    below = [path[len(root):] for root in MEDIA_ROOTS if path.startswith(root + os.sep)]
    if path in MEDIA_ROOTS or not below:
        return False
    return any(part.startswith(".") for part in min(below, key=len).split(os.sep))


def normalize(name):
    for ch in "._-[]()+'":
        name = name.replace(ch, " ")
    return set(name.lower().split())


def ours(base):
    if base.endswith(".lapse-unsure") or base.endswith(".lapse"):
        return True
    suffix = ENGINE.get("suffix") or ""
    return bool(suffix) and base.endswith(suffix)


# Season, first and last episode in the file, season None for the bare number
# of a fansub
def episode_tag(name):
    match = re.search(r"[sS](\d{1,2})[ ._-]?[eE](\d{1,4})((?:-?[eE]\d{1,4}|-\d{1,4}(?![^ ._\-\[\]()]))*)", name)
    if match:
        first = last = int(match.group(2))
        for number in re.findall(r"\d+", match.group(3)):
            # a number far from the last one is part of the title
            if last < int(number) <= last + 3:
                last = int(number)
        return (int(match.group(1)), first, last)
    match = re.search(r"(?<!\d)(\d{1,2})[xX](\d{2})(?!\d)", name)
    if match:
        return (int(match.group(1)), int(match.group(2)), int(match.group(2)))
    # only " - 03", so that years, resolutions, "5.1" and "Part 2" do not count
    match = re.search(r"[ _.]-[ _.]+(\d{1,4})(?:v\d)?(?=$|[ _\[(]|\.(?!\d(?!\d)))", name)
    if match and not 1900 <= int(match.group(1)) <= 2099:
        return (None, int(match.group(1)), int(match.group(1)))
    return None


# Two years a year apart are often one film, released twice
def other_year(tokens, vtokens):
    ours, theirs = ({int(token) for token in side if re.fullmatch(r"(19|20)\d\d", token)} for side in (tokens, vtokens))
    return bool(ours and theirs) and all(abs(a - b) > 1 for a in ours for b in theirs)


def match_video(sbase, videos):
    tokens = normalize(sbase)
    stag = episode_tag(sbase)
    best, best_score = None, (0.0, 0)
    usable = []

    # a video of exactly this episode beats one that merely holds it
    exact = [video for video in videos if episode_tag(video[0]) == stag]
    if stag and exact:
        videos = exact

    for vbase, vpath in videos:
        vtag = episode_tag(vbase)
        # Two different episodes in one folder share nearly every other word,
        # so a tag that disagrees settles it before we look at anything else.
        # A bare number says nothing about one with a season
        if stag and vtag and (stag[0] is None) == (vtag[0] is None) \
                and (stag[0] != vtag[0] or not vtag[1] <= stag[1] <= vtag[2]):
            continue
        usable.append((vbase, vpath))

        vtokens = normalize(vbase)
        if not vtokens:
            continue
        # Part One of 2021 is not Part Two of 2024, however many words they share
        if not (stag and vtag) and other_year(tokens, vtokens):
            continue
        shared = len(vtokens & tokens)
        score = (shared / len(vtokens), shared)
        if score > best_score:
            best_score = score
            best = vpath

    if best and best_score[0] >= 0.5:
        return best
    # Nothing lined up by name, but if only one video can belong to it anyway
    # then the subtitle is for that one
    if len(usable) == 1:
        return usable[0][1]
    return None


def scan(path):
    videos = {}
    subtitles = {}

    if blocked(path) or hidden(path) or SKIP_DIRS.intersection(path.split(os.sep)):
        return videos, subtitles

    for root, dirs, files in os.walk(path):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS and not d.startswith(".")
                   and not blocked(os.path.join(root, d))]

        # The .sub beside a .idx is the picture data of a VobSub pair, the
        # .idx carries the times, so the engine reads that one and leaves
        # the .sub alone rather than taking it for a MicroDVD file
        pictures = {os.path.splitext(f)[0] for f in files if f.lower().endswith(".idx")}

        for filename in files:
            if filename.startswith("."):
                continue
            base, ext = os.path.splitext(filename)
            ext = ext.lower()
            full_path = os.path.join(root, filename)

            if ext in VIDEO_EXTS:
                videos.setdefault(root, []).append((base, full_path))
            elif ext == ".sub" and base in pictures:
                continue
            elif ext == ".xml" and not ttml(full_path):
                continue
            elif ext in SUBTITLE_EXTS and not ours(base):
                subtitles.setdefault(root, []).append((base, full_path))

    return videos, subtitles


# TTML is often saved as .xml, and so is plenty that is not a subtitle
def ttml(path):
    try:
        with open(path, "rb") as file:
            head = file.read(65536)
    except OSError:
        return False
    return any(re.search(r"<(tt:)?tt[\s>]", head.decode(code, "ignore"))
               for code in ("utf-8", "utf-16-le", "utf-16-be"))


def videos_in(directory):
    found = []
    try:
        for filename in sorted(os.listdir(directory)):
            if filename.startswith("."):
                continue
            base, ext = os.path.splitext(filename)
            if ext.lower() in VIDEO_EXTS:
                found.append((base, os.path.join(directory, filename)))
    except OSError:
        pass
    return found


def find_pairs(path, verbose=False):
    videos, subtitles = scan(path)
    pairs = []

    for directory in sorted(subtitles):
        candidates = videos.get(directory)
        # Scene releases drop the subtitles in a Subs folder beside the video
        if not candidates:
            candidates = videos_in(os.path.dirname(directory))

        for sbase, spath in subtitles[directory]:
            video = match_video(sbase, candidates) if candidates else None
            if video:
                pairs.append((video, spath))
            elif verbose:
                print("No video match for:", spath)

    return pairs


def wait_stable(path):
    # A file that is still being copied in gives us half a video, so leave it
    # alone until nothing has touched it for a while. A share whose clock
    # runs ahead of ours stamps every file in the future, and those are
    # taken as settled once they stop growing instead
    last = None
    for _ in range(60):
        if not running:
            return False
        try:
            info = os.stat(path)
        except OSError:
            return False
        age = time.time() - info.st_mtime
        if info.st_size > 0 and age > 30:
            return True
        if info.st_size > 0 and age < -60 and last == (info.st_size, info.st_mtime):
            return True
        last = (info.st_size, info.st_mtime)
        time.sleep(2)
    return False


def file_mtime(path):
    try:
        return os.path.getmtime(path)
    except OSError:
        return None


def previous_job(conn, video_path, srt_path):
    cur = conn.execute(
        "SELECT status, attempts, srt_mtime FROM sync_jobs WHERE video_path = ? AND srt_path = ?",
        (video_path, srt_path)
    )
    return cur.fetchone()


def replaced(row, mtime):
    srt_mtime = row[2]
    return mtime is not None and srt_mtime is not None and abs(mtime - srt_mtime) > 1


def needs_work(row, mtime):
    if row is None:
        return True

    status, attempts, _ = row
    # Somebody replaced the subtitle since we last wrote it, so it is a new job
    if replaced(row, mtime):
        return True
    if status in ("done", "lowconf", "undone"):
        return False
    return (attempts or 0) < MAX_ATTEMPTS


def job_line(video_path, srt_path):
    mode = ENGINE.get("mode") or MODE
    parts = [video_path, srt_path, mode]
    if mode == "split":
        parts.append(str(ENGINE.get("penalty") or PENALTY))
    parts += engine_flags()

    output = output_for(srt_path)
    if output:
        parts += ["--output", output]

    return " ".join(quoted(part) for part in parts)


def quoted(part):
    if not re.search(r'[\s"]', part):
        return part
    return '"%s"' % part.replace('"', '\\"')


def failed(conn, video_path, srt_path, attempts):
    print("Failed:", srt_path)
    if not ENGINE.get("dry_run"):
        save_result(conn, video_path, srt_path, None, {}, attempts, "failed")


def run_batch(conn, batch):
    global engine
    todo = list(batch)

    while todo:
        with engine_lock:
            # a pause during the scan found no engine to stop
            if not running or paused(conn):
                return
            engine = subprocess.Popen([LAPSE, "--batch"], stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, text=True)
        child = engine
        try:
            while todo:
                video, subtitle, attempts = todo[0]
                original = contents(subtitle) if restorable() else None
                clock = threading.Timer(TIMEOUT, force, [child])
                clock.start()
                try:
                    child.stdin.write(job_line(video, subtitle) + "\n")
                    child.stdin.flush()
                    line = child.stdout.readline()
                except OSError:
                    line = ""
                clock.cancel()
                drop_leftovers(subtitle, output_for(subtitle), unsure_for(subtitle))
                if not line:
                    break

                todo.pop(0)
                try:
                    values = json.loads(line)
                except ValueError:
                    values = {}
                if not values or values.get("error"):
                    failed(conn, video, subtitle, attempts)
                else:
                    finish(conn, video, subtitle, attempts, values, original)
        finally:
            with engine_lock:
                engine = None
            force(child)
            child.wait()

        if todo and (not running or paused(conn)):
            print("Stopped part way through, it will start over next time")
            return
        if todo:
            video, subtitle, attempts = todo.pop(0)
            print("The engine died or ran out of time on", subtitle)
            failed(conn, video, subtitle, attempts)


def save_result(conn, video_path, srt_path, backup_path, values, attempts, status):
    conn.execute(
        """
        INSERT OR REPLACE INTO sync_jobs
        (video_path, srt_path, backup_path, slope, intercept_ms, offset_ms, confidence, srt_mtime, attempts, status)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        """,
        (
            video_path,
            srt_path,
            backup_path,
            values.get("ratio", 1.0) - 1.0 if values.get("ratio") is not None else None,
            values.get("offset_ms"),
            values.get("offset_ms"),
            values.get("sigma"),
            file_mtime(srt_path),
            attempts,
            status,
        )
    )
    conn.commit()


def count_tracks(video_path):
    try:
        result = subprocess.run(
            ["ffprobe", "-v", "error", "-select_streams", "s",
             "-show_entries", "stream=index", "-of", "csv=p=0", video_path],
            capture_output=True, text=True, timeout=60)
    except Exception:
        return None
    if result.returncode != 0:
        return None
    found = 0
    for line in (result.stdout or "").splitlines():
        if line.strip():
            found = found + 1
    return found


def remember_tracks(conn, video_path):
    row = conn.execute("SELECT tracks FROM video_tracks WHERE video_path = ?",
                       (video_path,)).fetchone()
    if row is not None:
        return
    tracks = count_tracks(video_path)
    if tracks is None:
        return
    conn.execute("INSERT OR REPLACE INTO video_tracks (video_path, tracks) VALUES (?, ?)",
                 (video_path, tracks))
    conn.commit()


def contents(path):
    try:
        with open(path, "rb") as file:
            return file.read()
    except OSError:
        return None


def put_back(path, original):
    with open(path + ".tmp", "wb") as file:
        file.write(original)
    os.replace(path + ".tmp", path)


def finish(conn, video_path, srt_path, attempts, values, original=None):
    print("%s: %s offset=%sms sigma=%.1f agree=%.2f reference=%s" % (
        os.path.basename(srt_path), values.get("verdict"), values.get("offset_ms"),
        values.get("sigma", 0), values.get("agreement", 0), values.get("reference")))

    if ENGINE.get("dry_run"):
        return "dryrun"

    backup_path = srt_path + ".bak"
    if not os.path.exists(backup_path):
        backup_path = None

    status = "done"
    verdict = values.get("verdict")
    if values.get("unchanged"):
        print("Already in sync, left it alone:", srt_path)
        values["offset_ms"] = 0
    elif not values.get("written"):
        print("Left it alone, %s:" % (values.get("why") or "nothing lined up"), srt_path)
        status = "lowconf"
    elif verdict != "solid":
        # the engine wrote its guess beside the original rather than over it
        print("Not sure about this one, left the original and put the guess in",
              values.get("output"))
        status = "lowconf"

    confidence = values.get("sigma")
    if status == "done" and not values.get("unchanged") and MIN_CONFIDENCE > 0 \
            and confidence is not None and confidence < MIN_CONFIDENCE:
        status = "lowconf"
        written_to = values.get("output")
        try:
            if ENGINE.get("suffix") and written_to and written_to != srt_path:
                os.remove(written_to)
                print("Confidence %.2f is under %.2f, threw the result away: %s" % (confidence, MIN_CONFIDENCE, written_to))
            elif original is not None:
                put_back(srt_path, original)
                print("Confidence %.2f is under %.2f, put the original back: %s" % (confidence, MIN_CONFIDENCE, srt_path))
        except OSError as e:
            print("Could not undo the result under %.2f for %s: %s" % (MIN_CONFIDENCE, srt_path, e))

    save_result(conn, video_path, srt_path, backup_path, values, attempts, status)

    if status == "done" and translate.TARGETS and translate.ready():
        source = values.get("output") or srt_path
        for language in translate.TARGETS:
            print("Translating", os.path.basename(source), "to", language)
            translate.work(conn, source, language)

    return status


def run_scan(conn, path, verbose=False):
    global EXCLUDED, ENGINE

    if not os.path.isdir(path):
        return

    EXCLUDED = json.loads(setting(conn, "excluded", "[]"))
    ENGINE = engine_options(conn)
    if blocked(path):
        return

    unsupported = 0
    batch = []
    for video, subtitle in find_pairs(path, verbose):
        if not running or paused(conn):
            return

        if not utf8(video + subtitle):
            print("Cannot keep a record of a name that is not UTF-8, rename it to have it synced:",
                  os.fsencode(subtitle).decode("utf-8", "replace"))
            continue
        if not ENGINE.get("dry_run"):
            remember_tracks(conn, video)
        ext = os.path.splitext(subtitle)[1].lower()
        if ext not in ENGINE_FORMATS:
            unsupported += 1
            continue
        if translate.ours(conn, subtitle):
            continue
        if "\n" in video + subtitle:
            print("Cannot hand the engine a path with a line break in it:", subtitle)
            continue

        row = previous_job(conn, video, subtitle)
        mtime = file_mtime(subtitle)
        if not needs_work(row, mtime):
            continue

        if not wait_stable(video) or not wait_stable(subtitle):
            print("Still being written, leaving it for the next scan:", subtitle)
            continue

        attempts = 1
        if row and not replaced(row, mtime):
            attempts = (row[1] or 0) + 1
        batch.append((video, subtitle, attempts))

    if unsupported:
        print("Left", unsupported, "subtitles alone, the engine does not read those formats yet")

    if not batch:
        return

    print("Syncing", len(batch), "files")
    for video, subtitle, attempts in batch:
        print(" ", subtitle)

    run_batch(conn, batch)


# A pause drops what is in hand, so keep the folder for when it resumes
def sync_folder(conn, path, verbose=False):
    run_scan(conn, path, verbose)
    if paused(conn):
        jobs.put(path)


class MediaHandler(FileSystemEventHandler):
    def interesting(self, path):
        name = os.path.basename(path)
        if name.startswith("."):
            return False
        ext = os.path.splitext(name)[1].lower()
        return ext in VIDEO_EXTS or ext in SUBTITLE_EXTS

    def queue(self, path, is_directory):
        if is_directory:
            jobs.put(path)
        elif self.interesting(path):
            jobs.put(os.path.dirname(path))

    def on_created(self, event):
        self.queue(event.src_path, event.is_directory)

    def on_moved(self, event):
        self.queue(event.dest_path, event.is_directory)

    def on_closed(self, event):
        self.queue(event.src_path, event.is_directory)


def start_watching():
    handler = MediaHandler()
    observer = PollingObserver() if POLLING else Observer()
    watched = 0

    for root in MEDIA_ROOTS:
        if not os.path.isdir(root):
            print("Cannot watch, it is not mounted:", root)
            continue
        try:
            observer.schedule(handler, root, recursive=True)
            watched += 1
        except OSError as e:
            print("Cannot watch", root, "->", e)

    if not watched:
        print("Watching nothing, falling back to rescans only")
        return None

    observer.start()
    return observer


def settle(seconds):
    for _ in range(seconds):
        if not running:
            return
        time.sleep(1)


def take_pending():
    try:
        first = jobs.get(timeout=5)
    except queue.Empty:
        return set()
    if not running:
        return set()

    # A release lands as a pile of files, so let the rest of them turn up
    # before we go and look at the folder
    settle(10)
    directories = {first}
    while True:
        try:
            directories.add(jobs.get_nowait())
        except queue.Empty:
            break
    directories.discard(None)
    found = set()
    for path in sorted(directories):
        if not any(path.startswith(parent.rstrip(os.sep) + os.sep) for parent in found):
            found.add(path)
    return found


# The queue is what the loop sits and waits on, so put something in it to
# get out of that wait straight away instead of sitting out the timeout
def stop(signum, frame):
    global running
    running = False
    jobs.put(None)
    halt()


def main():
    global ENGINE_FORMATS, SUBTITLE_EXTS, ENGINE

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    os.makedirs(CACHE_DIR, exist_ok=True)
    os.environ["LAPSE_CACHE"] = CACHE_DIR
    prune_cache()

    conn = init_db()
    ENGINE = engine_options(conn)
    save_engine(conn, ENGINE)

    flags = engine_flags()
    if flags:
        print("Engine flags:", " ".join(flags))
    if ENGINE["suffix"]:
        print("Writing results as name%s.ext beside the original" % ENGINE["suffix"])
    if ENGINE["dry_run"]:
        print("Dry run, nothing will be written or recorded")

    ENGINE_FORMATS = engine_formats()
    # the engine reads TTML saved as .xml too, but has to look inside to know
    if ".ttml" in ENGINE_FORMATS:
        ENGINE_FORMATS.add(".xml")
    SUBTITLE_EXTS = SUBTITLE_EXTS | ENGINE_FORMATS
    print("Engine reads:", " ".join(sorted(ENGINE_FORMATS)))
    print("Library:", ", ".join(MEDIA_ROOTS))

    observer = start_watching() if SCAN else None

    server = None
    if WEB:
        try:
            server = web.start(WEB_PORT, jobs, MEDIA_ROOTS, DB_PATH, LAPSE, SCAN_INTERVAL,
                               halt, ENGINE_FORMATS)
            print("Web interface on port", WEB_PORT)
        except OSError as e:
            print("Could not open the web interface:", e)

    if SCAN:
        for root in MEDIA_ROOTS:
            if not os.path.isdir(root):
                print("Not mounted, nothing to scan there:", root)
                continue
            sync_folder(conn, root, verbose=True)
    last_scan = time.time()

    if SCAN:
        print("Watching for new files...")
    else:
        print("SCAN=0, not looking through the library, only answering requests")
    while running:
        if paused(conn):
            settle(5)
            continue

        for directory in take_pending():
            if not running:
                break
            sync_folder(conn, directory, verbose=True)

        interval = int(setting(conn, "scan_interval", SCAN_INTERVAL))
        if running and interval and time.time() - last_scan > interval:
            if SCAN:
                for root in MEDIA_ROOTS:
                    sync_folder(conn, root)
            prune_cache()
            last_scan = time.time()

    print("Shutting down")
    if server:
        server.shutdown()
    if observer:
        observer.stop()
        observer.join()
    conn.close()


if __name__ == "__main__":
    main()
