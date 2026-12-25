"""Append Farid timing observations and clock comparisons to a host SQLite database."""
import argparse
import http.client
import json
import sqlite3
import sys
import time
import urllib.request


def fetch(host, path):
    with urllib.request.urlopen(f"http://{host}/{path}", timeout=3) as response:
        return json.load(response)


def collect(db, host):
    row = db.execute("SELECT boot,last FROM batches WHERE host=? ORDER BY id DESC LIMIT 1",
                     (host,)).fetchone()
    after = row[1] if row else 0
    data = fetch(host, f"observations.json?after={after}")
    if row and row[0] != data["boot"]:
        data = fetch(host, "observations.json")
    now = time.time_ns()
    # Store whole batches. JSON preserves integer nanoseconds and future fields.
    with db:
        db.execute("INSERT INTO batches(host,received_ns,boot,last,data) VALUES(?,?,?,?,?)",
                   (host, now, data["boot"], data["last"], json.dumps(data, separators=(",", ":"))))
    if data["dropped"]:
        print(host, "lost events", data["dropped"], file=sys.stderr)
    status = fetch(host, "time_stat.json")
    with db:
        db.execute("INSERT INTO snapshots VALUES(?,?,?)",
                   (host, time.time_ns(), json.dumps(status, separators=(",", ":"))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hosts", nargs="+")
    parser.add_argument("--db", default="observations.sqlite")
    parser.add_argument("--interval", type=float, default=5)
    parser.add_argument("--once", action="store_true")
    args = parser.parse_args()
    if args.interval <= 0:
        parser.error("interval must be positive")
    db = sqlite3.connect(args.db)
    db.executescript("""
        CREATE TABLE IF NOT EXISTS batches(id INTEGER PRIMARY KEY, host TEXT, received_ns INTEGER,
            boot INTEGER, last INTEGER, data TEXT);
        CREATE INDEX IF NOT EXISTS cursor_idx ON batches(host,id);
        CREATE TABLE IF NOT EXISTS snapshots(host TEXT, received_ns INTEGER, data TEXT);
    """)
    while True:
        start = time.monotonic()
        failed = False
        for host in args.hosts:
            try:
                collect(db, host)
            except (OSError, http.client.HTTPException, ValueError, KeyError, TypeError) as error:
                failed = True
                print(host, error, file=sys.stderr)
        if args.once:
            return int(failed)
        time.sleep(max(0, args.interval - (time.monotonic() - start)))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        pass
