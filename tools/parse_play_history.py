#!/usr/bin/env python3
"""Parse a Nintendo 3DS PlayHistory.dat (PTM save) into daily play minutes.

Format (3dbrew, PTM Savegame):
  header: u32 start_entry, u32 num_entries
  entries: num_entries x 12 bytes, little-endian:
    u32 title_id_high, u32 title_id_low,
    u32 extra = (minutes_since_2000-01-01 << 4) | log_info
  log_info bits (LSB first):
    bit0: 0 = opening, 1 = closing
    bit1: 0 = full application, 1 = HOME Menu applet
    bit2: 0 = launch/quit, 1 = resume/suspend
  title_id 0xFFFFFFFFFFFFFFFF = special system event (sleep, shutdown, ...)

The 3DS clock has no timezone: timestamps are the console's local wall
clock, so we treat them as naive local time (America/Sao_Paulo for Daniel)
and never convert.

Output JSON groups minutes by calendar day and title, splitting sessions
that cross midnight, ready for the Vida Gamificada sync (same shape of
decision as the Switch sync: Pokemon titles -> pokemon, others -> jogos).
"""
import argparse
import json
import struct
import sys
from datetime import datetime, timedelta
from pathlib import Path

EPOCH = datetime(2000, 1, 1)
SPECIAL_TITLE = 0xFFFFFFFFFFFFFFFF
MAX_SESSION_MINUTES = 12 * 60  # discard longer pairings: missing close event

# Title IDs whose high word marks system titles/applets, not games.
# 0x00040010 = system application, 0x0004001B/0x00040030/0x0004009B etc.
# are system applets/modules. Games and homebrew use 0x00040000 (CTR
# application) or 0x00040002 (demo); DSiWare uses 0x00048004.
GAME_HIGH_WORDS = {0x00040000, 0x00040002, 0x00048004, 0x00048005}


def parse_entries(data: bytes):
    if len(data) < 8:
        raise ValueError("file too small to be PlayHistory.dat")
    start_entry, num_entries = struct.unpack_from("<II", data, 0)
    entries = []
    offset = 8
    # Ring buffer: when full, start_entry points at the oldest entry.
    total_slots = (len(data) - 8) // 12
    count = min(num_entries, total_slots)
    for i in range(count):
        slot = (start_entry + i) % total_slots if num_entries > total_slots else i
        high, low, extra = struct.unpack_from("<III", data, offset + slot * 12)
        log_info = extra & 0xF
        minutes = extra >> 4
        entries.append(
            {
                "title_id": (high << 32) | low,
                "when": EPOCH + timedelta(minutes=minutes),
                "log_info": log_info,
            }
        )
    entries.sort(key=lambda e: e["when"])
    return entries


def sessions_from(entries):
    """Pair launch/quit events per title, subtracting suspended time."""
    open_since = {}      # title_id -> datetime the current active stretch began
    accumulated = {}     # title_id -> minutes banked before a suspend
    sessions = []
    warnings = []

    def close(title_id, when, why):
        if title_id not in open_since and title_id not in accumulated:
            return
        minutes = accumulated.pop(title_id, 0)
        if title_id in open_since:
            minutes += int((when - open_since.pop(title_id)).total_seconds() // 60)
        if minutes <= 0:
            return
        if minutes > MAX_SESSION_MINUTES:
            warnings.append(
                f"discarded {minutes} min for {title_id:016x} ending {when} ({why})"
            )
            return
        sessions.append(
            {"title_id": title_id, "ended_at": when, "minutes": minutes}
        )

    for e in entries:
        title_id, when, info = e["title_id"], e["when"], e["log_info"]
        if title_id == SPECIAL_TITLE:
            # Sleep/shutdown/clock change: bank everything still open so a
            # missing quit event cannot inflate the next session.
            for tid in list(open_since):
                close(tid, when, "system event")
            continue
        if (title_id >> 32) not in GAME_HIGH_WORDS:
            continue
        closing = info & 0b001
        applet = info & 0b010
        suspend_resume = info & 0b100
        if applet:
            continue
        if not closing and not suspend_resume:  # launch
            if title_id in open_since:
                close(title_id, when, "relaunched while open")
            open_since[title_id] = when
        elif not closing and suspend_resume:  # resume
            if title_id not in open_since:
                open_since[title_id] = when
        elif closing and suspend_resume:  # suspend to HOME Menu
            if title_id in open_since:
                accumulated[title_id] = accumulated.get(title_id, 0) + int(
                    (when - open_since.pop(title_id)).total_seconds() // 60
                )
        else:  # quit
            close(title_id, when, "quit")
    return sessions, warnings


def daily_minutes(sessions, titles):
    """Split each session backwards from its end across calendar days."""
    days = {}
    for s in sessions:
        remaining = s["minutes"]
        cursor = s["ended_at"]
        while remaining > 0:
            midnight = cursor.replace(hour=0, minute=0, second=0, microsecond=0)
            available = int((cursor - midnight).total_seconds() // 60)
            chunk = min(remaining, available) if available > 0 else remaining
            day = (cursor - timedelta(minutes=chunk)).date().isoformat() \
                if available == 0 else cursor.date().isoformat()
            name = titles.get(f"{s['title_id']:016x}", f"3DS {s['title_id']:016x}")
            key = (day, name)
            days[key] = days.get(key, 0) + chunk
            remaining -= chunk
            cursor = midnight
    return [
        {"day": day, "title": title, "minutes": minutes,
         "category": "pokemon" if "pok" in title.lower() else "jogos"}
        for (day, title), minutes in sorted(days.items())
    ]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("play_history", help="path to PlayHistory.dat")
    ap.add_argument("--titles", help="JSON file mapping title_id hex -> name")
    ap.add_argument("--since", help="only days >= YYYY-MM-DD")
    args = ap.parse_args(argv)

    titles = {}
    if args.titles:
        titles = {k.lower(): v for k, v in
                  json.loads(Path(args.titles).read_text()).items()}
    entries = parse_entries(Path(args.play_history).read_bytes())
    sessions, warnings = sessions_from(entries)
    daily = daily_minutes(sessions, titles)
    if args.since:
        daily = [d for d in daily if d["day"] >= args.since]
    json.dump({"daily": daily, "warnings": warnings}, sys.stdout,
              ensure_ascii=False, indent=2)
    print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
