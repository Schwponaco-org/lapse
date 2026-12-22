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

import bazarr
import json
import os
import queue
import sqlite3
import subprocess
import subs
import threading
import time
import translate
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
PAGE = os.path.join(HERE, "index.html")
TIMEOUT = int(os.environ.get("TIMEOUT", "1800"))
DEFAULT_PAGE_SIZE = 100
MAX_PAGE_SIZE = 500
FOLDER_TTL = 60
JOB_SORTS = {"srt_path", "video_path", "offset_ms", "confidence", "created_at", "status", "id"}
NULLABLE_SORTS = {"offset_ms", "confidence"}

config = {}
waiting = queue.Queue()
_folders_cache = {"at": 0.0, "roots": None, "items": []}
_folders_lock = threading.Lock()


def db():
    conn = sqlite3.connect(config["db_path"], timeout=30)
    conn.row_factory = sqlite3.Row
    # LIKE only ignores case for a to z
    conn.create_function("has", 2, lambda text, words: words in (text or "").lower())
    return conn


def setting(conn, key, fallback):
    row = conn.execute("SELECT value FROM settings WHERE key = ?", (key,)).fetchone()
    return row[0] if row else fallback


def save_setting(conn, key, value):
    conn.execute("INSERT OR REPLACE INTO settings (key, value) VALUES (?, ?)", (key, str(value)))
    conn.commit()


def scan_folders():
    found = []
    for root in config["roots"]:
        found.append(root)
        sub = []
        try:
            with os.scandir(root) as entries:
                for entry in entries:
                    if entry.name.startswith("."):
                        continue
                    try:
                        if entry.is_dir():
                            sub.append(os.path.join(root, entry.name))
                    except OSError:
                        continue
        except OSError:
            continue
        sub.sort()
        found.extend(sub)
    return found


def folders(refresh=False):
    now = time.monotonic()
    roots = tuple(config["roots"])
    with _folders_lock:
        if (not refresh and _folders_cache["roots"] == roots
                and now - _folders_cache["at"] < FOLDER_TTL):
            return _folders_cache["items"]
    found = scan_folders()
    with _folders_lock:
        _folders_cache["at"] = time.monotonic()
        _folders_cache["roots"] = roots
        _folders_cache["items"] = found
    return found


def param(query, name, default=""):
    values = query.get(name)
    if not values:
        return default
    return values[0].strip()


def int_param(query, name, default, lo=None, hi=None):
    raw = param(query, name)
    try:
        value = int(raw) if raw else default
    except ValueError:
        value = default
    if lo is not None and value < lo:
        value = lo
    if hi is not None and value > hi:
        value = hi
    return value


def summary(conn=None):
    close = conn is None
    if close:
        conn = db()
    try:
        counts = {}
        for status, total in conn.execute("SELECT status, COUNT(*) FROM sync_jobs GROUP BY status"):
            counts[status] = total
        count_embedded = setting(conn, "count_embedded", "0") == "1"
        return {
            "paused": setting(conn, "paused", "0") == "1",
            "translate": {
                "ready": translate.ready(),
                "provider": translate.PROVIDER,
                "targets": translate.TARGETS,
                "waiting": waiting.qsize(),
            },
            "engine": json.loads(setting(conn, "engine", "{}")),
            "count_embedded": count_embedded,
            "films": films(conn, count_embedded),
            "interval": int(setting(conn, "scan_interval", config["interval"])),
            "excluded": json.loads(setting(conn, "excluded", "[]")),
            "roots": config["roots"],
            "counts": counts,
            "queued": config["jobs"].qsize(),
        }
    finally:
        if close:
            conn.close()


def jobs_page(query):
    page = int_param(query, "page", 1, lo=1)
    per_page = int_param(query, "per_page", DEFAULT_PAGE_SIZE, lo=1, hi=MAX_PAGE_SIZE)
    status = param(query, "status")
    search = param(query, "search")
    below_raw = param(query, "below")
    below = None
    if below_raw:
        try:
            below = float(below_raw)
        except ValueError:
            below = None

    sort = param(query, "sort", "created_at")
    if sort not in JOB_SORTS:
        sort = "created_at"
    order = "ASC" if param(query, "order", "desc").lower() == "asc" else "DESC"

    where = []
    params = []
    if status:
        where.append("status = ?")
        params.append(status)
    if search:
        where.append("has(srt_path || ' ' || video_path, ?)")
        params.append(search.lower())
    if below is not None:
        where.append("confidence IS NOT NULL AND confidence < ?")
        params.append(below)

    where_sql = (" WHERE " + " AND ".join(where)) if where else ""
    if sort in NULLABLE_SORTS:
        order_sql = "ORDER BY (%s IS NULL) ASC, %s %s, id DESC" % (sort, sort, order)
    elif sort == "id":
        order_sql = "ORDER BY id %s" % order
    else:
        order_sql = "ORDER BY %s %s, id DESC" % (sort, order)

    conn = db()
    try:
        total = conn.execute("SELECT COUNT(*) FROM sync_jobs").fetchone()[0]
        if where:
            filtered = conn.execute(
                "SELECT COUNT(*) FROM sync_jobs" + where_sql, params
            ).fetchone()[0]
        else:
            filtered = total

        pages = max(1, (filtered + per_page - 1) // per_page)
        if page > pages:
            page = pages
        offset = (page - 1) * per_page

        rows = conn.execute(
            "SELECT id, video_path, srt_path, offset_ms, confidence, status, attempts,"
            " backup_path, created_at FROM sync_jobs" + where_sql + " " + order_sql +
            " LIMIT ? OFFSET ?",
            params + [per_page, offset],
        ).fetchall()
    finally:
        conn.close()

    return {
        "jobs": [dict(row) for row in rows],
        "total": total,
        "filtered": filtered,
        "page": page,
        "per_page": per_page,
        "pages": pages,
    }


def translations_page(query):
    page = int_param(query, "page", 1, lo=1)
    per_page = int_param(query, "per_page", DEFAULT_PAGE_SIZE, lo=1, hi=MAX_PAGE_SIZE)
    search = param(query, "search")

    where_sql = ""
    params = []
    if search:
        where_sql = (" WHERE has(source_path || ' ' || output_path || ' ' || language"
                     " || ' ' || status || ' ' || COALESCE(detail, ''), ?)")
        params = [search.lower()]

    conn = db()
    try:
        total = conn.execute("SELECT COUNT(*) FROM translations").fetchone()[0]
        if where_sql:
            filtered = conn.execute(
                "SELECT COUNT(*) FROM translations" + where_sql, params
            ).fetchone()[0]
        else:
            filtered = total

        pages = max(1, (filtered + per_page - 1) // per_page)
        if page > pages:
            page = pages
        offset = (page - 1) * per_page

        rows = conn.execute(
            "SELECT id, source_path, output_path, language, provider, status, detail, created_at"
            " FROM translations" + where_sql + " ORDER BY id DESC LIMIT ? OFFSET ?",
            params + [per_page, offset],
        ).fetchall()
    finally:
        conn.close()

    return {
        "translations": [dict(row) for row in rows],
        "total": total,
        "filtered": filtered,
        "page": page,
        "per_page": per_page,
        "pages": pages,
    }


def folders_page(query):
    page = int_param(query, "page", 1, lo=1)
    per_page = int_param(query, "per_page", DEFAULT_PAGE_SIZE, lo=1, hi=MAX_PAGE_SIZE)
    search = param(query, "search")
    refresh = param(query, "refresh") == "1"

    found = folders(refresh=refresh)
    total = len(found)
    if search:
        needle = search.lower()
        matched = [path for path in found if needle in path.lower()]
    else:
        matched = found

    filtered = len(matched)
    pages = max(1, (filtered + per_page - 1) // per_page)
    if page > pages:
        page = pages
    start = (page - 1) * per_page

    return {
        "folders": matched[start:start + per_page],
        "total": total,
        "filtered": filtered,
        "page": page,
        "per_page": per_page,
        "pages": pages,
        "roots": config["roots"],
    }


def state():
    conn = db()
    try:
        answer = summary(conn)
        rows = conn.execute(
            "SELECT id, video_path, srt_path, offset_ms, confidence, status, attempts,"
            " backup_path, created_at FROM sync_jobs ORDER BY id DESC LIMIT 2000"
        ).fetchall()
        versions = conn.execute(
            "SELECT id, source_path, output_path, language, provider, status, detail, created_at"
            " FROM translations ORDER BY id DESC LIMIT 2000"
        ).fetchall()
        answer["jobs"] = [dict(row) for row in rows]
        answer["translations"] = [dict(row) for row in versions]
        answer["folders"] = folders()
        return answer
    finally:
        conn.close()


def undo(conn, ids):
    done = 0
    for job_id in ids:
        row = conn.execute("SELECT srt_path FROM sync_jobs WHERE id = ?", (job_id,)).fetchone()
        if not row:
            continue
        result = subprocess.run([config["lapse"], "--undo", row["srt_path"]],
                                capture_output=True, text=True, timeout=120)
        if result.returncode != 0:
            continue
        mtime = os.path.getmtime(row["srt_path"]) if os.path.exists(row["srt_path"]) else None
        conn.execute("UPDATE sync_jobs SET status = 'undone', backup_path = NULL, srt_mtime = ? WHERE id = ?",
                     (mtime, job_id))
        conn.commit()
        done += 1
    return done


def resync(conn, ids):
    if ids:
        marks = ",".join("?" * len(ids))
        rows = conn.execute("SELECT srt_path FROM sync_jobs WHERE id IN (%s)" % marks, ids).fetchall()
        conn.execute("DELETE FROM sync_jobs WHERE id IN (%s)" % marks, ids)
        directories = {os.path.dirname(row["srt_path"]) for row in rows}
    else:
        conn.execute("DELETE FROM sync_jobs")
        directories = set(config["roots"])
    conn.commit()

    for directory in directories:
        config["jobs"].put(directory)
    return len(directories)


def wanted_ids(body):
    return [int(value) for value in body.get("ids", [])]


def job(conn, job_id):
    return conn.execute(
        "SELECT id, video_path, srt_path, offset_ms, confidence, status FROM sync_jobs WHERE id = ?",
        (job_id,)
    ).fetchone()


def current(conn, row):
    suffix = json.loads(setting(conn, "engine", "{}")).get("suffix") or ""
    base, ext = os.path.splitext(row["srt_path"])
    synced = base + suffix + ext
    return synced if suffix and os.path.isfile(synced) else row["srt_path"]


def note_written(conn, row, path, offset, status="done"):
    conn.execute(
        "INSERT OR REPLACE INTO sync_jobs"
        " (video_path, srt_path, offset_ms, confidence, srt_mtime, attempts, status)"
        " VALUES (?, ?, ?, ?, ?, 1, ?)",
        (row["video_path"], path, offset, row["confidence"], os.path.getmtime(path), status)
    )


def output_mode(body):
    mode = body.get("output", "new")
    if mode not in ("new", "new_backup", "overwrite_backup", "overwrite"):
        raise RuntimeError("No such output mode: " + str(mode))
    return mode


# The engine moves a file in any format it writes, so the shift goes through
# it rather than through a second set of writers here
def shift_file(path, ms, mode):
    command = [config["lapse"], "--shift", str(ms), path, "--json"]
    if mode.startswith("new"):
        base, ext = os.path.splitext(path)
        command += ["--output", base + ".shifted" + ext]
    if mode == "new" or mode == "overwrite":
        command.append("--no-backup")

    result = subprocess.run(command, capture_output=True, text=True, timeout=600)
    values = engine_json(result.stdout or "")
    if not values or not values.get("written"):
        raise RuntimeError((result.stderr or "").strip() or "lapse could not move " + os.path.basename(path))
    return values.get("output") or path


def shift(conn, ids, ms, mode):
    if not ms:
        raise RuntimeError("Say how many milliseconds to move it by")

    for job_id in ids:
        row = job(conn, job_id)
        if not row:
            continue
        source = current(conn, row)
        written = shift_file(source, ms, mode)
        offset = (row["offset_ms"] or 0) + ms
        if written == row["srt_path"]:
            conn.execute("UPDATE sync_jobs SET offset_ms = ?, srt_mtime = ?, status = 'done' WHERE id = ?",
                         (offset, os.path.getmtime(written), job_id))
        elif written == source:
            conn.execute("UPDATE sync_jobs SET offset_ms = ?, status = 'done' WHERE id = ?", (offset, job_id))
        else:
            note_written(conn, row, written, offset)
        conn.commit()


def engine_json(text):
    for line in reversed(text.splitlines()):
        line = line.strip()
        if line.startswith("{"):
            try:
                return json.loads(line)
            except ValueError:
                pass
    return {}


def inside_library(path):
    for root in config["roots"]:
        if path == root or path.startswith(root + os.sep):
            return True
    return False


def subtitle(path):
    return os.path.splitext(path)[1].lower() in config["formats"]


def neighbours(conn, ids):
    found = []
    for job_id in ids:
        row = job(conn, job_id)
        if not row:
            continue
        folder = os.path.dirname(row["srt_path"])
        try:
            names = sorted(os.listdir(folder))
        except OSError:
            continue
        for name in names:
            if name.startswith("."):
                continue
            if subtitle(name):
                full = os.path.join(folder, name)
                if full not in found:
                    found.append(full)
    found.sort()
    return found


def sync_one(conn, row, reference, mode):
    target = row["srt_path"]
    command = [config["lapse"], reference, target, "--json"]
    # a video is the copy the subtitle was made for, so it is moved from that
    # one to its own video by their sound
    if not subtitle(reference):
        command = [config["lapse"], row["video_path"], target, "--from", reference, "--json"]

    if mode.startswith("new"):
        base, ext = os.path.splitext(target)
        command = command + ["--output", base + ".synced" + ext]
    if mode == "new" or mode == "overwrite":
        command.append("--no-backup")

    result = subprocess.run(command, capture_output=True, text=True, timeout=TIMEOUT)
    values = engine_json(result.stdout or "")
    if not values:
        raise RuntimeError((result.stderr or "").strip() or "lapse said nothing")

    written = values.get("output") or target
    if values.get("unchanged"):
        conn.execute("UPDATE sync_jobs SET offset_ms = 0, confidence = ?, status = 'done' WHERE id = ?",
                     (values.get("sigma"), row["id"]))
        return

    if not values.get("written") or not os.path.exists(written):
        conn.execute("UPDATE sync_jobs SET status = 'lowconf' WHERE id = ?", (row["id"],))
        return

    if values.get("verdict") == "solid":
        status = "done"
    else:
        status = "lowconf"

    if written == target:
        conn.execute(
            "UPDATE sync_jobs SET offset_ms = ?, confidence = ?, srt_mtime = ?, status = ? WHERE id = ?",
            (values.get("offset_ms"), values.get("sigma"),
             os.path.getmtime(written), status, row["id"])
        )
    elif mode.startswith("new"):
        note_written(conn, row, written, values.get("offset_ms"), status)
    else:
        conn.execute("UPDATE sync_jobs SET status = 'lowconf' WHERE id = ?", (row["id"],))


def reference_sync(conn, ids, reference, everything, mode):
    if not reference:
        raise RuntimeError("Say which subtitle is already correct")
    reference = os.path.normpath(reference)
    if not inside_library(reference) or not os.path.isfile(reference):
        raise RuntimeError("No such subtitle in the library: " + reference)

    if everything and not subtitle(reference):
        raise RuntimeError("Every other track can only be lined up against a subtitle")
    if everything:
        folder = os.path.dirname(reference)
        videos = set()
        for job_id in ids:
            row = job(conn, job_id)
            if row:
                videos.add(row["video_path"])
        ids = []
        for row in conn.execute("SELECT id, srt_path, video_path FROM sync_jobs"):
            if os.path.dirname(row["srt_path"]) == folder and row["video_path"] in videos:
                ids.append(row["id"])

    for job_id in ids:
        row = job(conn, job_id)
        if row and row["srt_path"] != reference:
            sync_one(conn, row, reference, mode)
            conn.commit()


def convert(conn, ids, want, drop):
    for job_id in ids:
        row = job(conn, job_id)
        if not row:
            continue
        source = current(conn, row)
        written = subs.convert(source, want, drop)
        note_written(conn, row, written, row["offset_ms"], row["status"])
        if drop and source == row["srt_path"]:
            conn.execute("DELETE FROM sync_jobs WHERE id = ?", (job_id,))
        conn.commit()


def films(conn, count_embedded):
    row = conn.execute(
        "SELECT"
        " COUNT(*) AS total,"
        " COALESCE(SUM(CASE WHEN ok = 0 THEN 1 ELSE 0 END), 0) AS none,"
        " COALESCE(SUM(CASE WHEN ok > 0 AND ok >= wanted THEN 1 ELSE 0 END), 0) AS full,"
        " COALESCE(SUM(CASE WHEN ok > 0 AND ok < wanted THEN 1 ELSE 0 END), 0) AS part"
        " FROM ("
        "  SELECT"
        "   j.video_path,"
        "   SUM(CASE WHEN j.status = 'done' THEN 1 ELSE 0 END) AS ok,"
        "   COUNT(*) + CASE WHEN ? THEN COALESCE(t.tracks, 0) ELSE 0 END AS wanted"
        "  FROM sync_jobs j"
        "  LEFT JOIN video_tracks t ON t.video_path = j.video_path"
        "  GROUP BY j.video_path"
        " )",
        (1 if count_embedded else 0,),
    ).fetchone()
    return {
        "total": row["total"],
        "full": row["full"],
        "part": row["part"],
        "none": row["none"],
    }


def queue_translations(conn, ids, language):
    if not language:
        raise RuntimeError("Say which language to translate into")
    if not translate.ready():
        raise RuntimeError("No translation provider is set up")
    for job_id in ids:
        row = job(conn, job_id)
        if not row:
            continue
        source = current(conn, row)
        output = translate.named(source, language)
        if translate.made_from(conn, output) == source and os.path.exists(output):
            continue
        translate.remember(conn, source, output, language, "waiting", "")
        waiting.put((source, language))


def worker():
    while True:
        source, language = waiting.get()
        conn = db()
        try:
            translate.work(conn, source, language)
        except Exception as e:
            print("Translation worker:", e)
        finally:
            conn.close()


def act(path, body):
    conn = db()
    try:
        if path == "/api/preview":
            row = job(conn, int(body.get("id", 0)))
            if not row:
                raise RuntimeError("That file is not on record any more")
            source = current(conn, row)
            try:
                cues = subs.preview(source)
            except RuntimeError:
                cues = []    # a format the preview cannot read is still one the engine can move
            return {"path": source, "cues": cues}
        elif path == "/api/shift":
            shift(conn, wanted_ids(body), int(body.get("ms", 0)), output_mode(body))
        elif path == "/api/neighbours":
            return {"paths": neighbours(conn, wanted_ids(body))}
        elif path == "/api/reference":
            reference_sync(conn, wanted_ids(body), (body.get("reference") or "").strip(),
                           bool(body.get("everything")), output_mode(body))
        elif path == "/api/convert":
            convert(conn, wanted_ids(body), (body.get("format") or "").lower(),
                    bool(body.get("drop")))
        elif path == "/api/embedded":
            save_setting(conn, "count_embedded", "1" if body.get("on") else "0")
        elif path == "/api/pause":
            hold = bool(body.get("paused"))
            save_setting(conn, "paused", "1" if hold else "0")
            if hold:
                config["halt"]()
        elif path == "/api/interval":
            save_setting(conn, "scan_interval", max(0, int(body.get("seconds", 0))))
        elif path == "/api/engine":
            saved = json.loads(setting(conn, "engine", "{}"))
            changed = json.loads(setting(conn, "engine_changed", "{}"))
            for key, value in (body.get("engine") or {}).items():
                if key in saved and saved[key] != value:
                    saved[key] = value
                    changed[key] = value
            save_setting(conn, "engine_changed", json.dumps(changed))
            save_setting(conn, "engine", json.dumps(saved))
        elif path == "/api/excluded":
            paths = [os.path.normpath(p.strip()) for p in body.get("paths", []) if isinstance(p, str) and p.strip()]
            save_setting(conn, "excluded", json.dumps(sorted(set(paths))))
        elif path == "/api/undo":
            undo(conn, wanted_ids(body))
        elif path == "/api/resync":
            resync(conn, wanted_ids(body))
        elif path == "/api/translate":
            queue_translations(conn, wanted_ids(body), (body.get("language") or "").strip())
        elif path == "/api/scan":
            with _folders_lock:
                _folders_cache["at"] = 0.0
            for root in config["roots"]:
                config["jobs"].put(root)
        else:
            return None
        return summary(conn)
    finally:
        conn.close()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, payload, code=200):
        body = json.dumps(payload).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        parsed = urllib.parse.urlsplit(self.path)
        path = parsed.path
        query = urllib.parse.parse_qs(parsed.query)
        if path == "/api/summary":
            self.reply(summary())
            return
        if path == "/api/jobs":
            self.reply(jobs_page(query))
            return
        if path == "/api/translations":
            self.reply(translations_page(query))
            return
        if path == "/api/folders":
            self.reply(folders_page(query))
            return
        if path == "/api/state":
            self.reply(state())
            return
        if path == "/api/version":
            try:
                self.reply(bazarr.version(config["lapse"]))
            except Exception as e:
                self.reply({"error": "could not ask lapse for its version: " + str(e)}, 500)
            return
        if path not in ("/", "/index.html"):
            self.reply({"error": "not found"}, 404)
            return
        with open(PAGE, "rb") as page:
            body = page.read()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if self.path.split("?")[0] == "/api/sync":
            try:
                bazarr.sync(self, config["lapse"], config["formats"])
            except bazarr.Refused as e:
                self.reply({"error": str(e)}, e.code)
            return

        # another site can have a browser send a form here without asking, but not
        # as json. scripts send no Origin and are let through as they are
        kind = (self.headers.get("Content-Type") or "").split(";")[0].strip().lower()
        if self.headers.get("Origin") and kind != "application/json":
            self.close_connection = True
            self.reply({"error": "send it as application/json"}, 403)
            return

        try:
            length = int(self.headers.get("Content-Length") or 0)
            if length < 0:
                raise ValueError    # reading -1 waits until the caller hangs up
            body = json.loads(self.rfile.read(length) or b"{}")
        except ValueError:
            self.close_connection = True
            self.reply({"error": "that was not json"}, 400)
            return

        try:
            answer = act(self.path.split("?")[0], body)
        except Exception as e:
            self.reply({"error": str(e)}, 400)
            return

        if answer is None:
            self.reply({"error": "not found"}, 404)
        else:
            self.reply(answer)


def start(port, jobs, roots, db_path, lapse, interval, halt, formats):
    config.update({"jobs": jobs, "roots": roots, "db_path": db_path, "lapse": lapse,
                   "interval": interval, "halt": halt, "formats": formats})
    with _folders_lock:
        _folders_cache["at"] = 0.0
        _folders_cache["roots"] = None
        _folders_cache["items"] = []

    server = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    threading.Thread(target=worker, daemon=True).start()
    return server
