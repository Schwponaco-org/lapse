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
#
# The parts of the docker service that need neither a container nor the engine.

import os
import shutil
import signal
import socket
import sys
import tempfile
import threading
import time
import types

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../docker"))
# watchdog is only there for main.py to import, nothing here watches anything
for name in ("watchdog", "watchdog.observers", "watchdog.observers.polling", "watchdog.events"):
    module = types.ModuleType(name)
    module.Observer = module.PollingObserver = module.FileSystemEventHandler = object
    sys.modules[name] = module

import main
import subs
import translate

failures = []


def check(ok, what):
    print(("ok    " if ok else "FAIL  ") + what)
    if not ok:
        failures.append(what)


def pairs(subtitle, videos, wanted):
    got = main.match_video(subtitle, [(video, video) for video in videos])
    check(got == wanted, "%s with %s gives %s" % (subtitle, videos, got))


print("== names")
pairs("Show.S01E1016.en", ["Show.S01E1015", "Show.S01E101"], None)
pairs("Show.S01E1016.en", ["Show.S01E1015", "Show.S01E1016"], "Show.S01E1016")

group = ["[Grp] My Show - 01 [1080p]", "[Grp] My Show - 02 [1080p]"]
pairs("[Grp] My Show - 03 [1080p].en", group, None)
pairs("[Grp] My Show - 03 [1080p].en", group + ["[Grp] My Show - 03v2 [720p]"], "[Grp] My Show - 03v2 [720p]")
pairs("My Show - 03.en", ["My Show - 01", "My Show - 02"], None)
pairs("Show.S01E03", ["Show - 03 [1080p]"], "Show - 03 [1080p]")
for other in ("Film - 2001", "Film - 1080p", "Film - 5.1", "Film x264 - [1080p]", "Film Part 2", "Ocean's 11"):
    pairs(other + ".en", ["Film - 01"], "Film - 01")

for double in ("Show.S01E01E02", "Show.S01E01-E02", "Show.S01E01-02"):
    for one in ("Show.S01E01.en", "Show.S01E02.en"):
        pairs(one, [double, "Show.S01E03"], double)
    pairs("Show.S01E02.en", [double, "Show.S01E02"], "Show.S01E02")
    pairs("Show.S01E03.en", [double], None)
pairs("Show.S01E05.en", ["Show.S01E01-10.Things", "Show.S01E02"], None)

pairs("Dune.Part.Two.2024.en", ["Dune.Part.One.2021", "Other.Film.2020"], None)
pairs("Dune.Part.Two.2024.en", ["Dune.Part.One.2021", "Dune.Part.Two.2024"], "Dune.Part.Two.2024")
pairs("Dune.Part.Two.2024.en", ["Dune.Part.One.2021"], "Dune.Part.One.2021")
pairs("The.Big.Film.2020.en", ["The.Big.Film.2019", "Heat.1995"], "The.Big.Film.2019")
pairs("2001.A.Space.Odyssey.en", ["2001 A Space Odyssey (1968)", "Heat (1995)"], "2001 A Space Odyssey (1968)")

work = tempfile.mkdtemp()


def put(name, text):
    path = os.path.join(work, name)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as file:
        file.write(text)
    return path


def text_of(path):
    with open(path) as file:
        return file.read()


print("== hidden folders")
main.MEDIA_ROOTS = [work]
put("lib/.stversions/Film.mkv", "")
put("lib/.stversions/Film.en.srt", "")
check(main.find_pairs(os.path.join(work, "lib/.stversions")) == [], "a hidden folder the watcher names is left alone")

print("== convert")
one = put("convert/Film.srt", "1\n00:00:01,000 --> 00:00:02,000\nnew\n")
put("convert/Film.vtt", "WEBVTT\n\nby hand\n")
put("convert/Film.vtt.bak", "older\n")
subs.convert(one, ".vtt", False)
check(text_of(one[:-4] + ".vtt.bak") == "older\n" and "by hand" in text_of(one[:-4] + ".vtt.bak2"),
      "neither the old backup nor the file in the way is lost")

print("== translate")
translate.KEY = "key"
translate.PROVIDER = "deepl"
translate.PROVIDERS["deepl"] = lambda texts, language: ["uno\n\ndos", ""]
two = put("translate/A.srt", "1\n00:00:01,000 --> 00:00:02,000\none\n\n2\n00:00:03,000 --> 00:00:04,000\ntwo\n")
translate.run(two, translate.named(two, "es"), "es")
check([cue[2] for cue in subs.cues_of(translate.named(two, "es"))] == [["uno dos"], ["two"]],
      "a line break or an empty answer does not cut a cue in two")

main.DB_PATH = os.path.join(work, "lapse.db")
conn = main.init_db()
asked = []


def slow(texts, language):
    asked.append(1)
    time.sleep(0.3)
    return texts


def translate_it(path):
    own = main.sqlite3.connect(main.DB_PATH, timeout=30)
    translate.work(own, path, "es")
    own.close()


translate.PROVIDERS["deepl"] = slow
three = put("translate/B.srt", "1\n00:00:01,000 --> 00:00:02,000\none\n")
threads = [threading.Thread(target=translate_it, args=(three,)) for _ in range(2)]
for thread in threads:
    thread.start()
for thread in threads:
    thread.join()
check(len(asked) == 1, "two threads translate a file once")

print("== pause and stop")
main.save_engine(conn, main.engine_defaults())
conn.execute("INSERT OR REPLACE INTO settings VALUES ('paused', '1')")
conn.commit()
main.sync_folder(conn, work)
check(main.jobs.get_nowait() == work, "a folder reached while paused is kept for later")
main.LAPSE = os.path.join(work, "no such engine")
main.run_batch(conn, [("video", one, 1)])    # raises if it starts the engine
check(True, "no engine is started while paused")

if hasattr(signal, "raise_signal"):
    free = []
    signal.signal(signal.SIGTERM, lambda *ignored: free.append(main.engine_lock.acquire(timeout=1)))
    with main.engine_lock:
        signal.raise_signal(signal.SIGTERM)
        time.sleep(0.1)
    check(free == [True], "a signal can stop the engine while the lock is held")

print("== drawings")
event = "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,"
check(translate.pull_lines([event + "{\\an7\\p1}m 0 0 l 9 9", event + "{\\pos(1,2)}hi"], True) == [(1, "{\\pos(1,2)}hi")],
      "a drawing is not sent off as text")

print("== a length that is not one, and a form from another site")
main.web.config.update(db_path=main.DB_PATH, roots=[work])
server = main.web.ThreadingHTTPServer(("127.0.0.1", 0), main.web.Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()


def answer_to(headers, body=b""):
    client = socket.create_connection(server.server_address, timeout=5)
    client.sendall(("POST /api/nothing HTTP/1.1\r\nHost: x\r\nConnection: close\r\n%s\r\n\r\n" % headers).encode() + body)
    with client.makefile("rb") as answer:
        code = int(answer.read().split()[1])
    client.close()
    return code


for length in ("-1", "abc"):
    check(answer_to("Content-Length: " + length) == 400, "400 for Content-Length " + length)
for kind, wanted in (("Origin: http://evil\r\nContent-Type: text/plain\r\n", 403),
                     ("Origin: http://evil\r\nContent-Type: application/json\r\n", 404), ("", 404)):
    check(answer_to(kind + "Content-Length: 2", b"{}") == wanted, "%d for %r" % (wanted, kind))
server.shutdown()

conn.close()
shutil.rmtree(work)

if failures:
    print("\n%d failed" % len(failures))
    sys.exit(1)
print("\nall good")
