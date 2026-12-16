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


# Run from the folder main.py is in. A database from 1.0 has to open, and a
# search has to find a name whatever the case of its letters
import os
import queue
import sqlite3
import sys
import tempfile

sys.path.insert(0, os.getcwd())
import main
import web

main.DB_PATH = os.path.join(tempfile.mkdtemp(), "lapse.db")
old = sqlite3.connect(main.DB_PATH)
old.execute("""
    CREATE TABLE sync_jobs (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        video_path TEXT NOT NULL,
        srt_path TEXT NOT NULL,
        backup_path TEXT,
        slope REAL,
        intercept_ms REAL,
        status TEXT DEFAULT 'pending',
        created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
    )
""")
old.execute("INSERT INTO sync_jobs (video_path, srt_path) VALUES ('/media/\u00c6r\u00f8.mkv', '/media/\u00c6r\u00f8.srt')")
old.commit()
old.close()

main.init_db().close()
web.config.update(db_path=main.DB_PATH, roots=[], interval=0, jobs=queue.Queue())

for words, found in (("", 1), ("\u00e6r\u00f8", 1), ("\u00c6R\u00d8", 1), ("%", 0)):
    got = web.jobs_page({"search": [words]})["filtered"]
    if got != found:
        print("FAIL: searching for %r found %d, expected %d" % (words, got, found))
        sys.exit(1)

print("a database from 1.0 opens and can be searched")
