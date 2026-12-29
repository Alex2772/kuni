#!/usr/bin/env python3
"""The report over kuni's maintenance journal (logs/maintenance.jsonl): one row per run, so the
production logs answer, per maintenance session — did it run and how did it end, what the pyramid
did (entries, digests per level, failed — split into no answer vs rejected answer, retried,
repaired, links written by the model against links added by code, why it stopped), what the
linkify changed per scope, the sleep and the
page-list events (a draft the nightly pass rejected as not about its subject is a row of its own,
page.draft_rejected, with the reason and what the model check said) — plus a per-day section for the dump
events (entries, pages created vs updated, pieces rejected) and a final anomalies list (a session without
its end, failed or aborted sessions, any maintenance.error, failed digests, a list enqueued that was never
delivered, a sleep extended by more than an hour). Pages written by the model between a session's
sleep.end and the next session.begin (the dumps that followed the sleep) are counted on the sleep row.

Built to stay correct on what it will meet in the wild: unknown events are ignored, missing fields
print blank, a truncated last line (an interrupted append) is skipped with a note. The sleep
(sleep.begin/end/extended) and the page-list events (pages.pass, pages.list_enqueued /
list_delivered / list_acted) do not exist yet — the columns render empty until the nightly tasks
start writing them.

    python scripts/maintenance_report.py logs/maintenance.jsonl [more.jsonl ...] [--verbose] [--json]

Run from the working directory of the instance (the journal path is relative to it). `-` reads the
journal from stdin. Standard library only, Python 3.9+. Tests: scripts/maintenance_report_test.py,
run the same way.
"""
import argparse
import datetime
import json
import sys

LONG_EXTENSION_MIN = 60     # minutes: a sleep extended by more than this is an anomaly


def parse_ts(ts):
    """The journal's UTC ISO timestamp -> aware datetime; None for a missing/broken one."""
    if not ts:
        return None
    try:
        return datetime.datetime.fromisoformat(str(ts).replace("Z", "+00:00"))
    except ValueError:
        return None


def local_str(ts):
    """>>> local time of a journal timestamp ('' when absent): the sessions are the local night."""
    moment = parse_ts(ts)
    if moment is None:
        return ""
    return moment.astimezone().strftime("%Y-%m-%d %H:%M:%S")


def duration_str(begin_ts, end_ts, seconds=None):
    """The wall duration ('' when neither the end nor the seconds field is there)."""
    begin, end = parse_ts(begin_ts), parse_ts(end_ts)
    if begin is not None and end is not None:
        total = round((end - begin).total_seconds())
    elif isinstance(seconds, (int, float)):
        total = round(seconds)
    else:
        return ""
    hours, rest = divmod(total, 3600)
    minutes, secs = divmod(rest, 60)
    return f"{hours}:{minutes:02d}:{secs:02d}"


def load_events(paths):
    """The journal events of one or more files (`-` is stdin), in order, with notes: a truncated
    last line (an append interrupted mid-write) is skipped with a note, unparseable lines too."""
    events, notes = [], []

    def lines_of(path):
        if path == "-":
            return sys.stdin.read().splitlines(True)
        with open(path, encoding="utf-8") as f:
            return f.readlines()

    for path in paths:
        lines = lines_of(path)
        for no, line in enumerate(lines, 1):
            text = line.strip()
            if not text:
                continue
            truncated = no == len(lines) and not line.endswith("\n")
            try:
                row = json.loads(text)
            except ValueError:
                notes.append(f"{path}:{no}: {'truncated last line' if truncated else 'unparseable line'} skipped")
                continue
            if not isinstance(row, dict) or "event" not in row:
                notes.append(f"{path}:{no}: not an event, skipped")
                continue
            events.append(row)
    return events, notes


def _as_int(fields, key, default=""):
    value = fields.get(key)
    return value if isinstance(value, int) and not isinstance(value, bool) else default


def _as_str(fields, key, default=""):
    value = fields.get(key)
    return value if isinstance(value, str) else default


def _as_titles(fields, *keys):
    """The title list of the first key present (the page-list events may carry created/grown/
    candidates/written/not_written as `*_titles` or bare)."""
    for key in keys:
        value = fields.get(key)
        if isinstance(value, list):
            return [v for v in value if isinstance(v, str)]
    return []


def _new_session(row):
    return {
        "id": row.get("session", ""),
        "trigger": _as_str(row, "trigger"),
        "begin_ts": None,
        "end_ts": None,
        "outcome": "",
        "error": "",
        "seconds": None,
        "pyramid": {"plan": {}, "levels": {}, "digests": 0, "failed": 0, "failed_transport": 0,
                    "failed_format": 0, "given_up": 0, "retried": 0, "repaired": 0,
                    "links_model": 0, "links_code": 0, "stopped_by": ""},
        "linkify": {},
        "sleep": {},
        "organizer": {},
        "pages_lists": [],
        "dumps_after_sleep": {"created": [], "updated": []},
    }


def build_report(events):
    """Sessions (in begin order), the per-day dump sections and the anomalies, from the raw events."""
    sessions = {}   # session id -> row, in first-appearance order
    dumps = []      # the events outside every maintenance run (empty session, trigger "dump")
    enqueued = []   # (ts, row) of pages.list_enqueued, for the never-delivered anomaly
    for row in events:
        event, session_id = row.get("event"), row.get("session", "")
        fields = {k: v for k, v in row.items() if k not in ("ts", "session", "trigger", "event")}
        if session_id:
            session = sessions.setdefault(session_id, _new_session(row))
            if event == "session.begin":
                session["trigger"] = _as_str(row, "trigger") or session["trigger"]
                session["begin_ts"] = row.get("ts")
            elif event == "session.end":
                session["end_ts"] = row.get("ts")
                session["outcome"] = _as_str(fields, "outcome")
                session["error"] = _as_str(fields, "error")
                seconds = fields.get("seconds")
                if isinstance(seconds, (int, float)):
                    session["seconds"] = seconds
                if reason := _as_str(fields, "organizer_stopped_by"):
                    session["organizer"].update(stopped_by=reason, completed=fields.get("organizer_completed"))
            elif event == "pyramid.plan":
                session["pyramid"]["plan"] = {
                    "entries_used": _as_int(fields, "entries_used"),
                    "entries_skipped": _as_int(fields, "entries_skipped"),
                    "clusters": _as_int(fields, "clusters"),
                }
            elif event == "pyramid.level_done":
                level = fields.get("level")
                if isinstance(level, int):
                    session["pyramid"]["levels"][level] = {
                        "built": _as_int(fields, "built"),
                        "failed": _as_int(fields, "failed"),
                        "kept": _as_int(fields, "kept"),
                        "digests": _as_int(fields, "digests"),
                    }
            elif event == "pyramid.digest":
                p = session["pyramid"]
                p["digests"] += 1
                if _as_str(fields, "outcome") == "failed":
                    p["failed"] += 1
                    # `reason` splits the failures the way the abort guard sees them: transport (the endpoint
                    # gave no answer) vs format (an answer came back and was rejected)
                    reason = _as_str(fields, "reason")
                    if reason == "transport":
                        p["failed_transport"] += 1
                    elif reason == "format":
                        p["failed_format"] += 1
                elif _as_str(fields, "outcome") == "given_up":
                    # a cluster the give-up cache has written off: journaled instead of a request
                    p["given_up"] += 1
                p["retried"] += _as_int(fields, "links_retried", 0)
                p["repaired"] += _as_int(fields, "links_repaired", 0)
                p["links_model"] += _as_int(fields, "links_model", 0)
                p["links_code"] += _as_int(fields, "links_code", 0)
            elif event == "pyramid.done":
                p = session["pyramid"]
                p["stopped_by"] = _as_str(fields, "stopped_by")
                # the done line's counts are authoritative when present (older journals have no reason field)
                for key in ("failed_transport", "failed_format", "given_up"):
                    value = fields.get(key)
                    if isinstance(value, int) and not isinstance(value, bool):
                        p[key] = value
            elif event == "linkify.done":
                session["linkify"] = {
                    "applied": fields.get("applied"),
                    "mode": _as_str(fields, "mode"),
                    "entries": (_as_int(fields, "scanned_entries"), _as_int(fields, "changed_entries"),
                                _as_int(fields, "links_entries")),
                    "digests": (_as_int(fields, "scanned_digests"), _as_int(fields, "changed_digests"),
                                _as_int(fields, "links_digests")),
                    "pages": (_as_int(fields, "scanned_pages"), _as_int(fields, "changed_pages"),
                              _as_int(fields, "links_pages")),
                }
            elif event == "organizer.done":
                outcome = _as_str(fields, "outcome")
                reason = _as_str(fields, "stopped_by")
                completed = {"done": True, "pending": False}.get(outcome)
                if completed is None and reason in ("complete", "no-work"):
                    completed = True
                session["organizer"] = {
                    "stopped_by": reason,
                    "completed": completed,
                    "tokens": _as_int(fields, "tokens"),
                }
            elif event in ("sleep.begin", "sleep.end", "sleep.extended"):
                if event == "sleep.begin":
                    session["sleep"]["begin_ts"] = row.get("ts")
                    session["sleep"]["sleep_minutes"] = fields.get("sleep_minutes")
                elif event == "sleep.end":
                    session["sleep"]["end_ts"] = row.get("ts")
                    session["sleep"]["slept_minutes"] = fields.get("slept_minutes")
                    session["sleep"]["extended_minutes"] = fields.get("extended_minutes")
                else:
                    session["sleep"]["waited_minutes"] = fields.get("waited_minutes")
            elif event in ("pages.pass", "pages.list_enqueued", "pages.list_delivered", "pages.list_acted",
                           "page.draft_rejected"):
                item = {"event": event, "ts": row.get("ts"), "entries_scanned": fields.get("entries_scanned")}
                for key in ("created", "grown", "candidates", "written", "not_written"):
                    if (key + "_titles" in fields) or (key in fields):
                        item[key] = _as_titles(fields, key + "_titles", key)
                if event == "page.draft_rejected":
                    item["title"] = _as_str(fields, "title")
                    item["reason"] = _as_str(fields, "reason")
                    item["about"] = _as_str(fields, "about")
                session["pages_lists"].append(item)
                if event == "pages.list_enqueued":
                    enqueued.append((row.get("ts"), item))
        else:
            dumps.append(row)

    # the pages the model wrote between a session's sleep.end and the next session.begin belong to
    # the dumps that followed the sleep: counted on the sleep row
    begins = sorted(s["begin_ts"] or "" for s in sessions.values() if s["begin_ts"])
    for session in sessions.values():
        sleep_end = session["sleep"].get("end_ts")
        if not sleep_end:
            continue
        following = next((b for b in begins if b > sleep_end), None)
        for row in dumps:
            ts = row.get("ts") or ""
            if row.get("event") != "page.written" or not ts > sleep_end:
                continue
            if following is not None and ts >= following:
                continue
            title = _as_str(row, "title")
            if title:
                key = "created" if row.get("created") is True else "updated"
                session["dumps_after_sleep"][key].append(title)

    # ------------------------------------------------------------------ anomalies
    anomalies = []
    for session in sessions.values():
        label = f"{session['id']} ({session['trigger']})"
        if session["begin_ts"] and not session["end_ts"]:
            anomalies.append(f"{label}: started {local_str(session['begin_ts'])}, no session.end")
        elif session["outcome"] in ("failed", "aborted"):
            error = f": {session['error']}" if session["error"] else ""
            anomalies.append(f"{label}: {session['outcome']}{error}")
        if session["organizer"].get("completed") is False:
            anomalies.append(f"{label}: page editor left work pending ({session['organizer']['stopped_by']})")
        if session["pyramid"]["failed"]:
            message = f"{label}: {session['pyramid']['failed']} digest(s) failed"
            if session["pyramid"]["failed_transport"]:
                message += f", {session['pyramid']['failed_transport']} of them without an answer"
            anomalies.append(message)
        if session["sleep"].get("extended_minutes") is not None:
            extended = session["sleep"]["extended_minutes"]
            if isinstance(extended, (int, float)) and extended > LONG_EXTENSION_MIN:
                anomalies.append(f"{label}: sleep extended by {extended:g} min (> {LONG_EXTENSION_MIN})")
    delivered_ts = [row.get("ts") or "" for row in dumps if row.get("event") == "pages.list_delivered"]
    for ts, _item in enqueued:
        if not any(d > ts for d in delivered_ts):
            anomalies.append(f"pages.list_enqueued at {local_str(ts)} was never delivered")
    for row in events:
        if row.get("event") == "maintenance.error":
            session_id = row.get("session", "")
            where = f" ({session_id})" if session_id else ""
            anomalies.append(f"maintenance.error{where}: {_as_str(row, 'stage')}: {_as_str(row, 'what')}")

    # ------------------------------------------------------------------ days (dump events)
    days = {}
    for row in dumps:
        moment = parse_ts(row.get("ts"))
        day = moment.astimezone().strftime("%Y-%m-%d") if moment else "unknown"
        day_row = days.setdefault(day, {"dumps": 0, "entries": 0, "pages_created": [], "pages_updated": [],
                                        "pieces_rejected": 0, "errors": 0})
        event = row.get("event")
        if event == "dump.saved":
            day_row["dumps"] += 1
            day_row["entries"] += _as_int(row, "entries", 0)
            day_row["pieces_rejected"] += _as_int(row, "pieces_rejected", 0)
        elif event == "page.written":
            title = _as_str(row, "title")
            if title:
                (day_row["pages_created"] if row.get("created") is True else day_row["pages_updated"]).append(title)
        elif event == "maintenance.error":
            day_row["errors"] += 1
    days = dict(sorted(days.items()))

    return {"sessions": list(sessions.values()), "days": days, "anomalies": anomalies}


def _scope_str(scope):
    scanned, changed, links = scope
    if scanned == "" and changed == "" and links == "":
        return ""
    return f"{scanned} scanned, {changed} changed, {links} links"


def _titles(list_value):
    return f" [{', '.join(list_value)}]" if list_value else ""


def session_lines(session, verbose):
    lines = [f"{session['id'] or '?':<15}  {session['trigger']:<9} {local_str(session['begin_ts']):<19} "
             f"{duration_str(session['begin_ts'], session['end_ts'], session['seconds']):>8}  {session['outcome']}"]
    pyramid = session["pyramid"]
    if pyramid["plan"] or pyramid["levels"] or pyramid["digests"]:
        plan = pyramid["plan"]
        parts = []
        if plan:
            parts.append(f"entries {plan['entries_used']} used / {plan['entries_skipped']} skipped"
                         + (f", {plan['clusters']} clusters" if plan["clusters"] != "" else ""))
        for level in sorted(pyramid["levels"]):
            lvl = pyramid["levels"][level]
            parts.append(f"L{level} {lvl['built']} built of {lvl['digests']}"
                         + (f", {lvl['failed']} failed" if lvl["failed"] else "")
                         + (f", {lvl['kept']} kept" if lvl["kept"] else ""))
        if pyramid["digests"]:
            failed = f"{pyramid['failed']} failed"
            if pyramid["failed_transport"] or pyramid["failed_format"]:
                failed += (f" ({pyramid['failed_transport']} no answer, "
                           f"{pyramid['failed_format']} rejected)")
            parts.append(f"digests {pyramid['digests']} ({failed}), "
                         f"retried {pyramid['retried']}, repaired {pyramid['repaired']}, "
                         f"links model {pyramid['links_model']} / code {pyramid['links_code']}")
            if pyramid["given_up"]:
                parts.append(f"given up {pyramid['given_up']} (--retry-given-up retries)")
        if pyramid["stopped_by"]:
            parts.append(f"stopped by {pyramid['stopped_by']}")
        lines.append("    pyramid: " + " | ".join(parts))
    if session["linkify"]:
        linkify = session["linkify"]
        applied = "applied" if linkify["applied"] is True else "dry run" if linkify["applied"] is False else ""
        scopes = [f"{name} {_scope_str(linkify[name])}" for name in ("entries", "digests", "pages")
                  if _scope_str(linkify[name])]
        lines.append("    linkify: " + (f"{applied}, " if applied else "") + f"mode {linkify['mode']} | "
                     + " | ".join(scopes))
    sleep = session["sleep"]
    if sleep:
        lines.append("    sleep: planned {} min, slept {} min, extended {} min".format(
            *("" if sleep.get(key) is None else sleep.get(key)
              for key in ("sleep_minutes", "slept_minutes", "extended_minutes"))))
    organizer = session["organizer"]
    if organizer:
        state = {True: "finished", False: "left work pending"}.get(organizer.get("completed"), "stopped")
        tokens = organizer.get("tokens")
        usage = f", {tokens} tokens" if tokens is not None else ""
        lines.append(f"    page editor {state} ({organizer['stopped_by']}){usage}")
    for item in session["pages_lists"]:
        bits = []
        if item.get("entries_scanned") is not None:
            bits.append(f"scanned {item['entries_scanned']}")
        for key in ("created", "grown", "candidates", "written", "not_written"):
            if key in item:
                bits.append(f"{key} {len(item[key])}" + (_titles(item[key]) if verbose else ""))
        if item.get("reason") is not None:
            rejected = f'rejected "{item.get("title", "")}" ({item["reason"]}'
            if item.get("about"):
                rejected += f": {item['about']}"
            bits.append(rejected + ")")
        lines.append(f"    {item['event']}: " + ", ".join(bits))
    after = session["dumps_after_sleep"]
    if after["created"] or after["updated"]:
        lines.append(f"    pages written after the sleep: {len(after['created'])} created"
                     f"{_titles(after['created']) if verbose else ''}, {len(after['updated'])} updated"
                     f"{_titles(after['updated']) if verbose else ''}")
    if session["error"]:
        lines.append(f"    error: {session['error']}")
    return lines


def render_text(report, verbose=False):
    out = []
    for session in report["sessions"]:
        out.extend(session_lines(session, verbose))
    out.append("")
    for day, day_row in report["days"].items():
        out.append(f"dumps {day}: {day_row['dumps']} dumps, {day_row['entries']} entries"
                   f", pages created {len(day_row['pages_created'])}, updated {len(day_row['pages_updated'])}"
                   f", {day_row['pieces_rejected']} pieces rejected"
                   + (f", {day_row['errors']} errors" if day_row["errors"] else ""))
        if verbose and (day_row["pages_created"] or day_row["pages_updated"]):
            out.append(f"    pages: {', '.join(day_row['pages_created'] + day_row['pages_updated'])}")
    out.append("")
    if report["anomalies"]:
        out.append("anomalies:")
        out.extend(f"  - {a}" for a in report["anomalies"])
    else:
        out.append("anomalies: none")
    for note in report.get("notes", ()):
        out.append(f"note: {note}")
    return "\n".join(out)


def main(argv=None):
    ap = argparse.ArgumentParser(description=next(line for line in __doc__.splitlines() if line.strip()))
    ap.add_argument("journals", nargs="+", help="maintenance.jsonl files, or - for stdin")
    ap.add_argument("--verbose", action="store_true", help="show the page titles of the lists")
    ap.add_argument("--json", action="store_true", help="machine-readable output with the same content")
    args = ap.parse_args(argv)
    events, notes = load_events(args.journals)
    report = build_report(events)
    report["notes"] = notes
    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    else:
        print(render_text(report, verbose=args.verbose))


if __name__ == "__main__":
    main()
