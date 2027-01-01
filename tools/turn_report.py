"""Summarize structured turn events from a local serial capture; never echo raw lines."""
import argparse
from pathlib import Path
import re

EVENT = re.compile(r"\bturn: id=(\d+) t=(\d+) stage=(\w+)(.*)")
ACTIONS = {"get", "louder", "quieter", "unknown", "off", "volume", "other", "none", "ambiguous"}
ACTIONS.update(map(str, range(11)))
RESULTS = set("ok no_command overrun unconfigured offline clock websocket transport timeout model "
              "protocol api audio_limit decode encode send tool resample playback capture_failed interrupted context empty_response".split())


def report(path: Path) -> int:
    active: dict[str, dict[str, str]] = {}
    count = 0
    with path.open(encoding="utf-8", errors="replace") as log:
        for line in log:
            event = EVENT.search(line)
            if not event:
                continue
            turn, timestamp, stage, fields = event.groups()
            if stage in {"idle", "failed", "capture_overrun", "no_command", "waiting", "playing"}:
                continue
            if stage in {"wake", "follow_up"} and turn in active:
                print(f"#{turn} incomplete")
            row = active.setdefault(turn, {})
            if stage in {"search_start", "search_ok", "search_failed"}:
                row[stage] = timestamp
            if stage == "follow_up":
                row["connection"] = "follow_up"
            if stage == "conversation_end":
                row["exit"] = "voice"
            if stage in {"no_quiet_gap", "session_lost", "session_limit"}:
                row["exit"] = stage
            if stage == "window_timeout":
                row["exit"] = "silence"
            if stage == "context_ready":
                row["connection"] = "continued"
                row["sync_ms"] = timestamp
            if stage in {"warm", "cold", "reconnect"}:
                row["connection"] = stage
            if stage in {"capture", "configured", "upload_start", "first_append", "uploaded", "commit"}:
                row[stage] = timestamp
            if stage in {"first_audio", "play", "response_done"}:
                row.setdefault(stage, timestamp)
            row.update(re.findall(r"(\w+)=([-.\w]+)", fields))
            if stage != "end":
                continue
            count += 1
            result = row.get("result", "")
            hint, action = row.get("hint", ""), row.get("action", "")
            if result not in RESULTS or hint not in ACTIONS or action not in ACTIONS:
                print(f"#{turn} unsupported record")
                active.pop(turn)
                continue

            def number(key: str) -> str:
                value = row.get(key, "")
                return value if re.fullmatch(r"-?\d+(\.\d+)?", value) else "-"

            mismatch = hint in {"louder", "quieter", *map(str, range(1, 11))} and hint != action
            change = f" {number('from')}->{number('to')}" if "from" in row else ""
            def interval(start: str, end: str) -> str:
                a, b = number(start), number(end)
                return str(max(0, int(b) - int(a))) if a.isdigit() and b.isdigit() else "-"

            # response.done may arrive while the DAC is starting.
            stream = number("streaming")
            if number("play").isdigit() and number("response_done").isdigit():
                stream = str(int(int(row["play"]) < int(row["response_done"])))
            # A tool confirmation has its own audio after a spoken preamble.
            first = interval("capture", "first_audio")
            if first == "-":
                first = number("first_ms")
            context = f" exit={row['exit']}" if row.get("exit") in {"voice", "silence", "no_quiet_gap", "session_lost", "session_limit"} else ""
            if "search_start" in row:
                outcome = next((name for name in ("search_ok", "search_failed") if name in row), "end")
                label = outcome.removeprefix("search_") if outcome != "end" else result
                context += f" search={label} search_ms={interval('search_start', outcome)}"
            if "sync_ms" in row:
                context += f" sync_ms={number('sync_ms')}"
            if "mute_us" in row:
                context += (f" pa_off={number('pa_off')} mute_us={number('mute_us')}"
                            f" cut_ms={number('cut_ms')}/{number('received_ms')} cancel={number('cancel')}")
            print(f"#{turn} {result}{context} asr={hint} tool={action}{change}"
                  f" link={row.get('connection', '-')} wait_ms={interval('capture', 'configured')}"
                  f" lead_ms={interval('first_append', 'capture')}"
                  f" upload_ms={interval('upload_start', 'uploaded')} tail_ms={interval('capture', 'commit')}"
                  f" drops={number('dma')}/{number('queue')} first_ms={first}"
                  f" play_ms={number('play_ms')} stream={stream}"
                  f" gap_ms={number('max_write_gap_ms')}" + (" CHECK_INTENT" if mismatch else ""))
            active.pop(turn)
    for turn in active:
        print(f"#{turn} incomplete")
    return 0 if count else 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    raise SystemExit(report(parser.parse_args().log))
