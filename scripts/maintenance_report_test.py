#!/usr/bin/env python3
"""Tests of maintenance_report against a synthetic journal built here (fictional titles only): a
clean sleep with the dumps that followed it, a CLI pyramid build that aborted, a dry-run linkify,
a list enqueued and never delivered, a sleep extended past the hour, a truncated last line and
unknown events.

    python -P scripts/maintenance_report_test.py

from the repository root (any working directory works: the script is imported through its own
directory, taken from __file__). Standard library only, Python 3.9+.
"""
import contextlib
import io
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import maintenance_report as mr


def ev(ts, session, trigger, event, **fields):
    row = {"ts": ts, "session": session, "trigger": trigger, "event": event}
    row.update(fields)
    return row


def journal_text():
    """The synthetic journal: four sessions, some dump events, an unknown event, a truncated tail."""
    lines = [
        # -- the clean sleep of the night, its dumps follow before the next session begins
        ev("2026-12-11T02:40:12.000Z", "20261211-024012", "sleep", "session.begin"),
        ev("2026-12-11T02:40:13.000Z", "20261211-024012", "sleep", "sleep.begin", sleep_minutes=480),
        ev("2026-12-11T10:40:30.000Z", "20261211-024012", "sleep", "sleep.end", slept_minutes=480,
           extended_minutes=0),
        ev("2026-12-11T10:41:00.000Z", "", "dump", "page.written", title="Лиса", created=True, entries_linked=2),
        ev("2026-12-11T10:42:00.000Z", "", "dump", "page.written", title="Белка", created=False),
        ev("2026-12-11T10:43:00.000Z", "", "dump", "dump.saved", entries=4, pages_created=1, pages_updated=1,
           pieces_rejected=1, seconds=190.5),
        ev("2026-12-11T10:43:10.000Z", "20261211-024012", "sleep", "pages.pass", entries_scanned=200,
           created_titles=["Лиса"], grown_titles=["Белка"], candidates_titles=["Незнакомец"]),
        ev("2026-12-11T10:43:15.000Z", "20261211-024012", "sleep", "page.draft_rejected",
           title="Незнакомец", reason="model-someone-else", about="Белка"),
        ev("2026-12-11T10:44:00.000Z", "", "dump", "pages.list_delivered",
           grown_titles=["Белка"], candidates_titles=["Незнакомец"]),
        ev("2026-12-11T10:45:00.000Z", "", "dump", "pages.list_acted",
           written_titles=["Белка"], not_written_titles=["Незнакомец"]),
        ev("2026-12-11T10:46:00.000Z", "20261211-024012", "sleep", "session.end", seconds=12248.0,
           outcome="done"),
        # an event that does not exist in the vocabulary: ignored, and it must not break anything
        ev("2026-12-11T10:43:20.000Z", "20261211-024012", "sleep", "sleep.dream", about="Тестовая тема"),
        # -- a cli pyramid build that aborted after repeated failures
        ev("2026-12-11T11:00:00.000Z", "20261211-110000", "cli", "session.begin"),
        ev("2026-12-11T11:00:01.000Z", "20261211-110000", "cli", "pyramid.plan", entries_used=900,
           entries_skipped=3, clusters=30, given_up=1),
        ev("2026-12-11T11:05:00.000Z", "20261211-110000", "cli", "pyramid.digest", level=1, id="digest-L1-0001",
           outcome="built", attempts=1, links_retried=1, links_code=3, links_model=10, links_repaired=0,
           seconds=41.0),
        ev("2026-12-11T11:06:00.000Z", "20261211-110000", "cli", "pyramid.digest", level=1, id="digest-L1-0002",
           outcome="failed", reason="transport", attempts=3, seconds=120.0),
        ev("2026-12-11T11:06:30.000Z", "20261211-110000", "cli", "pyramid.digest", level=1, id="digest-L1-0003",
           outcome="given_up", attempts=0, seconds=0.0),
        ev("2026-12-11T11:07:00.000Z", "20261211-110000", "cli", "pyramid.level_done", level=1, built=5,
           failed=1, given_up=1, kept=2, digests=30),
        ev("2026-12-11T11:08:00.000Z", "20261211-110000", "cli", "pyramid.done", built=5, failed=1,
           failed_transport=1, failed_format=0, given_up=1, kept=2,
           levels=1, entries_used=900, entries_skipped=3, seconds=480.0, stopped_by="aborted"),
        ev("2026-12-11T11:08:01.000Z", "20261211-110000", "cli", "session.end", seconds=480.5, outcome="aborted",
           error="1 request in a row got no answer (--abort-after)"),
        # -- a dry-run linkify
        ev("2026-12-11T11:30:00.000Z", "20261211-113000", "cli", "session.begin"),
        ev("2026-12-11T11:30:04.000Z", "20261211-113000", "cli", "linkify.done", applied=False, mode="titles",
           scanned_entries=300, changed_entries=12, links_entries=45, scanned_digests=40, changed_digests=3,
           links_digests=10, scanned_pages=12, changed_pages=2, links_pages=3, seconds=4.0),
        ev("2026-12-11T11:30:04.100Z", "20261211-113000", "cli", "session.end", seconds=4.1, outcome="done"),
        # -- the next night: the sleep overran its extension, a list was enqueued and never delivered,
        #    and the run never ended
        ev("2026-12-12T02:40:00.000Z", "20261212-024000", "sleep", "session.begin"),
        ev("2026-12-12T02:40:01.000Z", "20261212-024000", "sleep", "sleep.begin", sleep_minutes=300),
        ev("2026-12-12T08:00:00.000Z", "20261212-024000", "sleep", "sleep.end", slept_minutes=300,
           extended_minutes=90),
        ev("2026-12-12T08:00:02.000Z", "20261212-024000", "sleep", "pages.list_enqueued",
           grown_titles=["Лиса"], candidates_titles=["Незнакомец"]),
        ev("2026-12-12T08:00:03.000Z", "20261212-024000", "sleep", "pages.list_acted",
           written_titles=["Белка"], not_written_titles=["Незнакомец"]),
        ev("2026-12-12T08:00:04.000Z", "", "dump", "maintenance.error", stage="diary-save",
           what="an entry was not stored: embedding failed"),
    ]
    return "\n".join(json.dumps(line, ensure_ascii=False) for line in lines) + "\n"


class ReportTest(unittest.TestCase):
    def setUp(self):
        fd, self.path = tempfile.mkstemp(suffix=".jsonl")
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(journal_text())
            f.write('{"ts": "2026-12-12T05:00:00.0')   # the truncated tail of an interrupted append
        self.events, self.notes = mr.load_events([self.path])
        self.report = mr.build_report(self.events)
        self.report["notes"] = self.notes

    def tearDown(self):
        os.unlink(self.path)

    def by_id(self, session_id):
        return next(s for s in self.report["sessions"] if s["id"] == session_id)

    def test_page_editor_pending_is_reported_separately(self):
        run = "20261211-024012"
        report = mr.build_report([
            ev("2026-12-11T02:40:12.000Z", run, "sleep", "session.begin"),
            ev("2026-12-11T02:42:00.000Z", run, "sleep", "organizer.done",
               outcome="pending", stopped_by="no-progress", tokens=4300),
            ev("2026-12-11T10:46:00.000Z", run, "sleep", "session.end", outcome="pending",
               organizer_stopped_by="no-progress", organizer_completed=False),
        ])
        self.assertIn("page editor left work pending (no-progress), 4300 tokens", mr.render_text(report))
        self.assertTrue(any("page editor left work pending (no-progress)" in note for note in report["anomalies"]))

    # 1 the clean sleep: outcome, duration, and the dumps that followed the sleep counted on the row
    def test_clean_sleep(self):
        s = self.by_id("20261211-024012")
        self.assertEqual(s["outcome"], "done")
        self.assertEqual(s["trigger"], "sleep")
        self.assertEqual(mr.duration_str(s["begin_ts"], s["end_ts"]), "8:05:48")
        self.assertEqual(s["dumps_after_sleep"], {"created": ["Лиса"], "updated": ["Белка"]})
        self.assertEqual(s["sleep"]["sleep_minutes"], 480)
        self.assertEqual(s["sleep"]["slept_minutes"], 480)
        self.assertEqual(s["sleep"]["extended_minutes"], 0)
        # the unknown sleep.dream event left no trace; the draft rejection is a row of its own
        self.assertEqual(len(s["pages_lists"]), 2)
        self.assertEqual(s["pages_lists"][0]["event"], "pages.pass")
        self.assertEqual(s["pages_lists"][0]["entries_scanned"], 200)
        self.assertEqual(s["pages_lists"][0]["created"], ["Лиса"])
        self.assertEqual(s["pages_lists"][1]["event"], "page.draft_rejected")
        self.assertEqual((s["pages_lists"][1]["title"], s["pages_lists"][1]["reason"], s["pages_lists"][1]["about"]),
                         ("Незнакомец", "model-someone-else", "Белка"))
        # the dump that followed carried the list (delivered) and she answered it (acted):
        # written_titles/not_written_titles render as list columns
        delivered = next(r for r in self.events if r["event"] == "pages.list_delivered")
        self.assertEqual(delivered["grown_titles"], ["Белка"])
        acted = next(r for r in self.events if r["event"] == "pages.list_acted")
        self.assertEqual((acted["written_titles"], acted["not_written_titles"]),
                         (["Белка"], ["Незнакомец"]))

    # 2 the aborted cli build: the outcome, the digest counters split into no answer vs rejected, the link
    #    sums, why it stopped
    def test_aborted_build(self):
        s = self.by_id("20261211-110000")
        self.assertEqual(s["outcome"], "aborted")
        self.assertEqual(s["error"], "1 request in a row got no answer (--abort-after)")
        self.assertEqual(mr.duration_str(s["begin_ts"], s["end_ts"]), "0:08:01")
        p = s["pyramid"]
        self.assertEqual(p["plan"]["entries_used"], 900)
        self.assertEqual(p["plan"]["entries_skipped"], 3)
        self.assertEqual(p["plan"]["clusters"], 30)
        self.assertEqual(p["levels"][1], {"built": 5, "failed": 1, "kept": 2, "digests": 30})
        self.assertEqual((p["digests"], p["failed"]), (3, 1))
        self.assertEqual((p["failed_transport"], p["failed_format"]), (1, 0))
        self.assertEqual(p["given_up"], 1)
        self.assertEqual((p["retried"], p["repaired"]), (1, 0))
        self.assertEqual((p["links_model"], p["links_code"]), (10, 3))
        self.assertEqual(p["stopped_by"], "aborted")

    # 3 the dry-run linkify: journaled with applied=false and the per-scope counters
    def test_dry_run_linkify(self):
        s = self.by_id("20261211-113000")
        self.assertEqual(s["outcome"], "done")
        self.assertEqual(s["linkify"]["applied"], False)
        self.assertEqual(s["linkify"]["mode"], "titles")
        self.assertEqual(s["linkify"]["entries"], (300, 12, 45))
        self.assertEqual(s["linkify"]["digests"], (40, 3, 10))
        self.assertEqual(s["linkify"]["pages"], (12, 2, 3))

    # 4 the anomalies: the run without its end, the aborted one, its failed digest, the error, the
    #   never-delivered list, the overlong extension
    def test_anomalies(self):
        anomalies = "\n".join(self.report["anomalies"])
        self.assertIn("20261212-024000 (sleep): started", anomalies)
        self.assertIn("no session.end", anomalies)
        self.assertIn("20261211-110000 (cli): aborted: 1 request in a row got no answer (--abort-after)",
                      anomalies)
        self.assertIn("20261211-110000 (cli): 1 digest(s) failed, 1 of them without an answer", anomalies)
        self.assertIn("maintenance.error: diary-save: an entry was not stored: embedding failed", anomalies)
        self.assertIn("pages.list_enqueued at", anomalies)
        self.assertIn("never delivered", anomalies)
        self.assertIn("sleep extended by 90 min (> 60)", anomalies)
        self.assertEqual(len(self.report["anomalies"]), 6)

    # 5 the per-day dump section: entries, pages created vs updated, pieces rejected, the error
    def test_days(self):
        day = lambda ts: mr.parse_ts(ts).astimezone().strftime("%Y-%m-%d")
        night, next_day = day("2026-12-11T10:43:00.000Z"), day("2026-12-12T08:00:04.000Z")
        self.assertEqual(list(self.report["days"]), [night, next_day])
        self.assertEqual(self.report["days"][night],
                         {"dumps": 1, "entries": 4, "pages_created": ["Лиса"], "pages_updated": ["Белка"],
                          "pieces_rejected": 1, "errors": 0})
        self.assertEqual(self.report["days"][next_day],
                         {"dumps": 0, "entries": 0, "pages_created": [], "pages_updated": [],
                          "pieces_rejected": 0, "errors": 1})

    # 6 the truncated last line is skipped with a note; the events before it survived
    def test_truncated_line(self):
        self.assertEqual(len(self.events), 29)   # everything but the truncated fragment
        self.assertEqual(len(self.notes), 1)
        self.assertIn("truncated last line skipped", self.notes[0])

    # 7 the text rendering: the rows and the anomalies list, titles only with --verbose
    def test_render_text(self):
        plain = mr.render_text(self.report)
        self.assertIn("20261211-024012  sleep", plain)
        self.assertIn("stopped by aborted", plain)
        self.assertIn("digests 3 (1 failed (1 no answer, 0 rejected))", plain)
        self.assertIn("given up 1 (--retry-given-up retries)", plain)
        self.assertIn("dry run, mode titles", plain)
        self.assertIn("pages written after the sleep: 1 created, 1 updated", plain)
        self.assertIn("created 1, grown 1, candidates 1", plain)
        self.assertIn("rejected \"Незнакомец\" (model-someone-else: Белка)", plain)   # the draft rejection row
        self.assertIn("written 1, not_written 1", plain)   # the acted list of the dump
        self.assertNotIn("Лиса [", plain)            # no titles without --verbose
        self.assertIn("anomalies:", plain)
        self.assertIn("note:", plain)                # the truncated line's note

        verbose = mr.render_text(self.report, verbose=True)
        self.assertIn("created 1 [Лиса]", verbose)
        self.assertIn("written 1 [Белка]", verbose)
        self.assertIn("not_written 1 [Незнакомец]", verbose)
        self.assertIn("pages: Лиса, Белка", verbose)   # the day section's titles

    # 8 --json: the same content, machine-readable
    def test_json_output(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            mr.main([self.path, "--json"])
        parsed = json.loads(out.getvalue())
        self.assertEqual(len(parsed["sessions"]), 4)
        self.assertEqual(parsed["sessions"][1]["outcome"], "aborted")
        self.assertEqual(len(parsed["anomalies"]), 6)
        self.assertEqual(len(parsed["notes"]), 1)

    # 9 the plain cli run over two files and stdin: the events concatenate in order
    def test_multiple_sources(self):
        second = self.path + ".2"
        with open(second, "w", encoding="utf-8") as f:
            f.write(json.dumps(ev("2026-12-13T02:00:00.000Z", "20261213-020000", "cli", "session.begin")) + "\n")
            f.write(json.dumps(ev("2026-12-13T02:00:05.000Z", "20261213-020000", "cli", "session.end",
                                  seconds=5, outcome="done")) + "\n")
        try:
            events, notes = mr.load_events([self.path, second])
            report = mr.build_report(events)
            self.assertEqual(len(report["sessions"]), 5)
            self.assertEqual(report["sessions"][-1]["id"], "20261213-020000")
            self.assertEqual(notes, [f"{self.path}:30: truncated last line skipped"])
        finally:
            os.unlink(second)

    # 10 missing fields render blank instead of crashing
    def test_missing_fields(self):
        row_path = self.path + ".3"
        with open(row_path, "w", encoding="utf-8") as f:
            f.write(json.dumps(ev("2026-12-14T02:00:00.000Z", "20261214-020000", "cli", "session.begin")) + "\n")
            f.write(json.dumps(ev("2026-12-14T03:00:00.000Z", "20261214-020000", "cli", "pyramid.digest",
                                  level=1)) + "\n")   # no outcome, no counters
            f.write(json.dumps(ev("2026-12-14T03:00:01.000Z", "20261214-020000", "cli", "session.end")) + "\n")
        try:
            events, _ = mr.load_events([row_path])
            report = mr.build_report(events)
            text = mr.render_text(report)
            self.assertEqual(report["sessions"][0]["outcome"], "")
            self.assertIn("digests 1 (0 failed)", text)
            self.assertNotIn("stopped by", text.split("pyramid:")[1].split("\n")[0])
        finally:
            os.unlink(row_path)


if __name__ == "__main__":
    unittest.main(verbosity=2)
