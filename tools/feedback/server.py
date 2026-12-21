"""Dice!Next developer inbox. Run behind a TLS reverse proxy; see README.md."""
import base64
import collections
import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import secrets
import sqlite3
import time
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LIMIT = 5 * 1024 * 1024
TICKET = re.compile(r"D[A-F0-9]{12}")
VERSION = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+")
STATES = ("open", "processing", "closed", "ignored")
ENV_FIELDS = ("core", "build", "os", "arch", "adapter", "adapterVersion", "app")
ATTACHMENTS = {
    "image/png": b"\x89PNG\r\n\x1a\n", "image/jpeg": b"\xff\xd8\xff",
    "text/plain": b"", "application/json": b"",
}


class Problem(Exception):
    def __init__(self, status, code):
        self.status, self.code = status, code


def check(value, status=400, code="invalid"):
    if not value:
        raise Problem(status, code)


def field(obj, name, size, required=False):
    value = obj.get(name, "")
    check(isinstance(value, str) and "\0" not in value and len(value.encode()) <= size)
    value = value.strip()
    check(value or not required)
    return value


def attachments(form):
    result = []
    files = form.get("attachments", [])
    check(isinstance(files, list) and len(files) <= 5)
    total = 0
    for item in files:
        check(isinstance(item, dict))
        mime = field(item, "type", 32)
        check(mime in ATTACHMENTS)
        data = field(item, "data", LIMIT, True)
        buf = base64.b64decode(data, validate=True)
        total += len(buf)
        check(0 < len(buf) and total <= 3 * 1024 * 1024 and buf.startswith(ATTACHMENTS[mime]))
        if not mime.startswith("image/"):
            buf.decode("utf-8")
        result.append(dict(name=field(item, "name", 160, True), type=mime, data=data))
    return result


def message(role, text, **extra):
    return dict(time=int(time.time()), role=role, text=text, **extra)


def public(doc):
    return {k: v for k, v in doc.items() if k not in ("digest", "nonces", "merged", "released")}


class Inbox:
    def __init__(self, path, admin, release=""):
        self.path, self.admin, self.release = path, admin, release
        self.salt = secrets.token_bytes(32)
        check(len(admin) >= 32 and (not release or (len(release) >= 32 and admin != release)))
        with closing(sqlite3.connect(path)) as conn:
            conn.executescript("""
                PRAGMA journal_mode=WAL;
                CREATE TABLE IF NOT EXISTS tickets (
                  id TEXT PRIMARY KEY, updated INTEGER NOT NULL, doc TEXT NOT NULL, files TEXT NOT NULL);
                CREATE INDEX IF NOT EXISTS updated ON tickets(updated);
                CREATE TABLE IF NOT EXISTS quota (bucket TEXT PRIMARY KEY, at INTEGER, hits INTEGER);
            """)

    @staticmethod
    def load(conn, code):
        record = conn.execute("SELECT doc FROM tickets WHERE id=?", (code,)).fetchone()
        return json.loads(record[0]) if record else None

    @staticmethod
    def save(conn, doc):
        doc["updated"] = int(time.time())
        conn.execute("UPDATE tickets SET doc=?,updated=? WHERE id=?",
                     (json.dumps(doc, ensure_ascii=False), doc["updated"], doc["id"]))
        return public(doc)

    def submit(self, conn, form, digest, peer):
        code = field(form, "id", 13, True)
        check(TICKET.fullmatch(code))
        old = self.load(conn, code)
        if old:
            check(hmac.compare_digest(digest, old["digest"]), 409, "duplicate")
            return public(old)
        bucket = hmac.new(self.salt, peer.encode(), "sha256").hexdigest()
        now = int(time.time())
        conn.execute("DELETE FROM quota WHERE at<?", (now - 600,))
        conn.execute("INSERT INTO quota VALUES(?,?,1) ON CONFLICT(bucket) DO UPDATE SET hits=hits+1",
                     (bucket, now))
        check(conn.execute("SELECT hits FROM quota WHERE bucket=?", (bucket,)).fetchone()[0] <= 30, 429, "rate")
        env = form.get("environment", {})
        check(isinstance(env, dict))
        files = attachments(form)
        text = field(form, "text", 6000, True)
        category = field(form, "category", 32) or "bug"
        check(category in ("bug", "idea", "other"))
        doc = dict(id=code, title=field(form, "title", 256, True), category=category,
                   module=field(form, "module", 80), contact=field(form, "contact", 240),
                   environment={k: field(env, k, 160) for k in ENV_FIELDS if k in env},
                   status="open", created=now, updated=now, messages=[message("user", text)],
                   digest=digest, nonces=[], fileCount=len(files))
        conn.execute("INSERT INTO tickets VALUES(?,?,?,?)",
                     (code, now, json.dumps(doc, ensure_ascii=False), json.dumps(files)))
        return public(doc)

    def user(self, conn, code, form, digest):
        doc = self.load(conn, code)
        check(doc and hmac.compare_digest(doc["digest"], digest), 404, "missing")
        action = form.get("action")
        if action == "get":
            return public(doc)
        nonce = field(form, "nonce", 64, True)
        if nonce in doc["nonces"]:
            return public(doc)
        check(action in ("close", "reply"))
        check(doc["status"] not in ("closed", "ignored"), 409, "closed")
        if action == "reply":
            text = field(form, "text", 6000, True)
            check(len(doc["messages"]) < 100, 409, "limit")
            last = doc["messages"][-1]
            check(last["role"] != "user" or last["text"] != text, 409, "duplicate")
            check(sum(m["role"] == "user" and m["time"] > time.time() - 60
                      for m in doc["messages"]) < 5, 429, "rate")
            doc["messages"].append(message("user", text))
        else:
            doc["status"] = "closed"
        doc["nonces"].append(nonce)
        return self.save(conn, doc)

    @staticmethod
    def all_docs(conn):
        for row in conn.execute("SELECT doc FROM tickets ORDER BY updated DESC,rowid DESC"):
            yield json.loads(row[0])

    def manage(self, conn, form):
        action = form.get("action")
        if action == "list":
            counts = {k: collections.Counter() for k in ["core", "adapter", "os", "status", "category"]}
            items = []
            page = form.get("page", 0)
            check(isinstance(page, int) and page >= 0)
            total = 0
            for doc in self.all_docs(conn):
                values = {k: doc.get(k) or doc["environment"].get(k) or "—" for k in counts}
                if any(form.get(k) and form[k] != v for k, v in values.items()):
                    continue
                if field(form, "search", 300).casefold() not in (
                        doc["id"] + doc["title"] + doc["module"] + doc["messages"][0]["text"]).casefold():
                    continue
                for k, v in values.items():
                    counts[k][v] += 1
                if total // 50 == page:
                    items.append({k: doc[k] for k in ("id", "title", "status", "category", "updated")})
                total += 1
            return dict(items=items, stats=counts, total=total)

        code = field(form, "id", 13, True)
        doc = self.load(conn, code)
        check(doc, 404, "missing")
        if action == "detail":
            result = public(doc)
            result["merged"] = doc.get("merged", "")
            result["attachments"] = json.loads(conn.execute("SELECT files FROM tickets WHERE id=?", (code,)).fetchone()[0])
            return result
        check(action == "edit")
        state = form.get("status", doc["status"])
        check(state in STATES)
        issue = field(form, "issue", 250)
        check(not issue or re.fullmatch(r"https://github\.com/DiceZone/[\w.-]+/issues/\d+", issue))
        version = field(form, "version", 48).lstrip("v")
        check(not version or VERSION.fullmatch(version))
        merged = field(form, "merged", 13)
        if merged:
            target = self.load(conn, merged)
            check(target and target["id"] != code and not target.get("merged"))
            check(not any(d.get("merged") == code for d in self.all_docs(conn)))
        text = field(form, "text", 6000)
        if text:
            check(len(doc["messages"]) < 120, 409, "limit")
            doc["messages"].append(message("team", text))
        doc.update(status=state, version=version, issue=issue, merged=merged)
        return self.save(conn, doc)

    def publish(self, conn, form):
        version = field(form, "version", 48, True).lstrip("v")
        check(VERSION.fullmatch(version))
        ids = {d["id"] for d in self.all_docs(conn) if d.get("version") == version and not d.get("merged")}
        changed = 0
        for doc in self.all_docs(conn):
            if doc.get("merged", doc["id"]) not in ids and doc["id"] not in ids:
                continue
            if doc.get("released") == version or doc["status"] == "ignored":
                continue
            doc["messages"].append(message("team", f"感谢你的反馈！此问题已在 Dice!Next v{version} 中修复。", event="released"))
            doc.update(status="closed", released=version, version=version)
            self.save(conn, doc)
            changed += 1
        return dict(changed=changed)

    def handle(self, path, token, body, peer):
        check(isinstance(body, dict))
        admin = hmac.compare_digest(token.encode(), self.admin.encode())
        if path == "/v1/admin":
            check(admin, 401, "unauthorized")
        elif path == "/v1/release":
            check(admin or (self.release and hmac.compare_digest(token.encode(), self.release.encode())), 401, "unauthorized")
        else:
            check(re.fullmatch(r"[a-fA-F0-9]{64}", token), 401, "unauthorized")
        digest = hashlib.sha256(token.encode()).hexdigest()
        with closing(sqlite3.connect(self.path, timeout=8)) as conn, conn:
            conn.execute("BEGIN IMMEDIATE")
            if path == "/v1/admin":
                return self.manage(conn, body)
            if path == "/v1/release":
                return self.publish(conn, body)
            if path == "/v1/tickets":
                return self.submit(conn, body, digest, peer)
            if re.fullmatch(r"/v1/tickets/D[A-F0-9]{12}", path):
                return self.user(conn, path.split("/")[-1], body, digest)
            raise Problem(404, "missing")


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass  # no request bodies, credentials or client addresses in logs

    def respond(self, status, value):
        html = isinstance(value, bytes)
        data = value if html else json.dumps(value, ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header("Content-Type", ("text/html" if html else "application/json") + "; charset=utf-8")
        self.send_header("Content-Security-Policy", "default-src 'self'; frame-ancestors 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; object-src 'none'; base-uri 'none'")
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if self.path == "/":
            return self.respond(200, Path(__file__).with_name("admin.html").read_bytes())
        self.respond(404, {"error": "missing"})

    def do_POST(self):
        self.connection.settimeout(15)
        try:
            size = int(self.headers.get("Content-Length", "0"))
            check(0 < size <= LIMIT, 413, "limit")
            auth = self.headers.get("Authorization", "")
            check(auth.startswith("Bearer "), 401, "unauthorized")
            peer = self.client_address[0]
            if os.getenv("FEEDBACK_TRUST_PROXY") == "1":
                peer = self.headers.get("X-Real-IP", peer)
            res = self.server.inbox.handle(self.path, auth[7:], json.loads(self.rfile.read(size)), peer)
            self.respond(200, res)
        except Problem as exc:
            self.respond(exc.status, {"error": exc.code})
        except (ValueError, TypeError, UnicodeError, RecursionError):
            self.respond(400, {"error": "invalid"})
        except (OSError, sqlite3.Error):
            self.respond(503, {"error": "unavailable"})


if __name__ == "__main__":
    os.umask(0o077)
    server = ThreadingHTTPServer((os.getenv("FEEDBACK_HOST", "127.0.0.1"), int(os.getenv("PORT", "8096"))), Handler)
    server.inbox = Inbox(os.getenv("FEEDBACK_DB", "feedback.db"), os.environ["FEEDBACK_ADMIN_KEY"],
                         os.getenv("FEEDBACK_RELEASE_KEY", ""))
    server.serve_forever()
