"""SQLite store for recorded PSU runs.

Schema (WAL mode)::

    runs(id, label, started_utc, ended_utc, source, notes, period_ms)
    segments(id, run_id, boot_id, first_seq, started_utc)
    samples(run_id, segment_id, seq, t_utc_ms, age_ms, v, i, p, flags)  UNIQUE(segment_id, seq)
    gaps(id, run_id, segment_id, after_seq, kind, detail)   kind: dropped | time | reboot
    status_snapshots(id, run_id, t_utc_ms, json)

``period_ms`` on ``runs`` is the sample period reported by the device; it is the
one column added to the documented schema (summaries need it to recognise gaps).
Nothing credential-like is ever stored here: callers only pass sample rows,
device status JSON and labels.
"""

import json
import sqlite3

SCHEMA = """
CREATE TABLE IF NOT EXISTS runs (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    label TEXT NOT NULL,
    started_utc TEXT NOT NULL,
    ended_utc TEXT,
    source TEXT NOT NULL,
    notes TEXT NOT NULL DEFAULT '',
    period_ms INTEGER NOT NULL DEFAULT 200
);
CREATE TABLE IF NOT EXISTS segments (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    run_id INTEGER NOT NULL REFERENCES runs(id),
    boot_id TEXT NOT NULL,
    first_seq INTEGER NOT NULL,
    started_utc TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS samples (
    run_id INTEGER NOT NULL REFERENCES runs(id),
    segment_id INTEGER NOT NULL REFERENCES segments(id),
    seq INTEGER NOT NULL,
    t_utc_ms INTEGER NOT NULL,
    age_ms INTEGER NOT NULL,
    v REAL NOT NULL,
    i REAL NOT NULL,
    p REAL NOT NULL,
    flags INTEGER NOT NULL,
    UNIQUE(segment_id, seq)
);
CREATE INDEX IF NOT EXISTS samples_run_t ON samples(run_id, t_utc_ms);
CREATE TABLE IF NOT EXISTS gaps (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    run_id INTEGER NOT NULL REFERENCES runs(id),
    segment_id INTEGER NOT NULL REFERENCES segments(id),
    after_seq INTEGER NOT NULL,
    kind TEXT NOT NULL CHECK (kind IN ('dropped','time','reboot')),
    detail TEXT NOT NULL DEFAULT ''
);
CREATE TABLE IF NOT EXISTS status_snapshots (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    run_id INTEGER NOT NULL REFERENCES runs(id),
    t_utc_ms INTEGER NOT NULL,
    json TEXT NOT NULL
);
"""


def open_db(path, readonly=False):
    """Open (and create if needed) the database in WAL mode."""
    if readonly:
        db = sqlite3.connect("file:%s?mode=ro" % path, uri=True)
    else:
        db = sqlite3.connect(path)
        db.execute("PRAGMA journal_mode=WAL")
        db.executescript(SCHEMA)
        db.commit()
    db.row_factory = sqlite3.Row
    db.execute("PRAGMA foreign_keys=ON")
    return db


def create_run(db, label, started_utc, source, notes, period_ms):
    cur = db.execute(
        "INSERT INTO runs(label, started_utc, source, notes, period_ms) VALUES (?,?,?,?,?)",
        (label, started_utc, source, notes, period_ms))
    db.commit()
    return cur.lastrowid


def end_run(db, run_id, ended_utc):
    db.execute("UPDATE runs SET ended_utc=? WHERE id=?", (ended_utc, run_id))
    db.commit()


def set_period(db, run_id, period_ms):
    db.execute("UPDATE runs SET period_ms=? WHERE id=?", (int(period_ms), run_id))
    db.commit()


def get_run(db, run_id):
    row = db.execute("SELECT * FROM runs WHERE id=?", (run_id,)).fetchone()
    return dict(row) if row else None


def list_runs(db):
    return [dict(r) for r in db.execute("SELECT * FROM runs ORDER BY id")]


def resolve_run(db, ref):
    """Run reference: an integer id (as int or str) or 'latest'. Raises KeyError."""
    if str(ref) == "latest":
        row = db.execute("SELECT MAX(id) FROM runs").fetchone()
        if row[0] is None:
            raise KeyError("no runs in database")
        return row[0]
    try:
        rid = int(ref)
    except (TypeError, ValueError):
        raise KeyError("bad run reference %r" % (ref,))
    if get_run(db, rid) is None:
        raise KeyError("no such run: %d" % rid)
    return rid


def get_or_create_segment(db, run_id, boot_id, first_seq, started_utc):
    row = db.execute("SELECT id FROM segments WHERE run_id=? AND boot_id=?",
                     (run_id, boot_id)).fetchone()
    if row:
        return row[0]
    cur = db.execute(
        "INSERT INTO segments(run_id, boot_id, first_seq, started_utc) VALUES (?,?,?,?)",
        (run_id, boot_id, first_seq, started_utc))
    db.commit()
    return cur.lastrowid


def list_segments(db, run_id):
    return [dict(r) for r in db.execute(
        "SELECT * FROM segments WHERE run_id=? ORDER BY id", (run_id,))]


def insert_samples(db, run_id, segment_id, rows):
    """Insert (seq, t_utc_ms, age_ms, v, i, p, flags) rows; duplicates are ignored.

    Returns the number of rows actually inserted.
    """
    before = db.total_changes
    db.executemany(
        "INSERT OR IGNORE INTO samples(run_id, segment_id, seq, t_utc_ms, age_ms, v, i, p, flags)"
        " VALUES (?,?,?,?,?,?,?,?,?)",
        [(run_id, segment_id) + tuple(r) for r in rows])
    db.commit()
    return db.total_changes - before


def count_samples(db, run_id):
    return db.execute("SELECT COUNT(*) FROM samples WHERE run_id=?", (run_id,)).fetchone()[0]


def add_gap(db, run_id, segment_id, after_seq, kind, detail=""):
    db.execute("INSERT INTO gaps(run_id, segment_id, after_seq, kind, detail) VALUES (?,?,?,?,?)",
               (run_id, segment_id, after_seq, kind, detail))
    db.commit()


def list_gaps(db, run_id):
    return [dict(r) for r in db.execute("SELECT * FROM gaps WHERE run_id=? ORDER BY id", (run_id,))]


def add_snapshot(db, run_id, t_utc_ms, status):
    db.execute("INSERT INTO status_snapshots(run_id, t_utc_ms, json) VALUES (?,?,?)",
               (run_id, int(t_utc_ms), json.dumps(status, sort_keys=True)))
    db.commit()


def get_snapshots(db, run_id):
    return [(r["t_utc_ms"], json.loads(r["json"])) for r in db.execute(
        "SELECT t_utc_ms, json FROM status_snapshots WHERE run_id=? ORDER BY t_utc_ms, id", (run_id,))]


def iter_samples(db, run_id):
    """All samples of a run ordered by segment then seq, as sqlite rows."""
    return db.execute(
        "SELECT s.segment_id, g.boot_id, s.seq, s.t_utc_ms, s.age_ms, s.v, s.i, s.p, s.flags "
        "FROM samples s JOIN segments g ON g.id = s.segment_id "
        "WHERE s.run_id=? ORDER BY s.segment_id, s.seq", (run_id,))
