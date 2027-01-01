"""Summarize structured turn events from a local serial capture; never echo raw lines."""
import argparse
from pathlib import Path
import re

EVENT = re.compile(r"\bturn: id=(\d+) t=(\d+) stage=(\w+)(.*)")
ACTIONS = {"get", "louder", "quieter", "unknown", "off", "volume", "other", "none", "ambiguous"}
ACTIONS.update(map(str, range(11)))
RESULTS = set("ok no_command overrun unconfigured offline clock websocket transport timeout model "
              "protocol api audio_limit decode encode send tool resample playback capture_failed interrupted context empty_response".split())
SEARCH_OUTCOMES = {"search_ok": "ok", "search_failed": "unverified", "search_cancelled": "cancelled", "search_timeout": "timeout"}


def report(path: Path) -> int:
    active: dict[str, dict[str, str]] = {}
    count = 0
    with path.open(encoding="utf-8", errors="replace") as log:
        for line in log:
            event = EVENT.search(line)
            if not event:
                continue
            turn, timestamp, stage, fields = event.groups()
            if stage in {"idle", "failed", "capture_overrun", "no_command", "waiting", "playing",
                         "speech_end", "speech_limit"}:
                continue
            if stage in {"wake", "follow_up"} and turn in active:
                print(f"#{turn} incomplete")
                active.pop(turn)
            row = active.setdefault(turn, {})
            if stage in {"output_ack_timeout", "volume"}:
                row[stage] = timestamp
            if stage == "search_start":
                row[stage] = timestamp
                # Associate playback with the latest search, not a previous one.
                for key in ("search_outcome", "search_end", "useful_play"):
                    row.pop(key, None)
            if (stage in SEARCH_OUTCOMES and int(timestamp) >= int(row.get("search_start", "0"))):
                row["search_outcome"] = stage
                row["search_end"] = timestamp
                row.pop("useful_play", None)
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
            if stage == "first_audio":
                row.setdefault(stage, timestamp)
            values = dict(re.findall(r"(\w+)=([-.\w]+)", fields))
            if stage == "play":
                # Each response can start the DAC separately. Keep the first
                # playback's own observation, not another response's completion.
                row.setdefault("streaming", values.pop("streaming", ""))
                # A preamble is not the answer. Find the first playback after
                # the matching search outcome, even when both share one turn.
                if "search_end" in row and int(timestamp) >= int(row["search_end"]):
                    row.setdefault("useful_play", timestamp)
            row.update(values)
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
            def interval(start: str, end: str, *, clamp: bool = True) -> str:
                a, b = number(start), number(end)
                if not a.isdigit() or not b.isdigit():
                    return "-"
                elapsed = int(b) - int(a)
                return str(max(0, elapsed)) if clamp or elapsed >= 0 else "-"

            stream = number("streaming")
            # A tool confirmation has its own audio after a spoken preamble.
            first = interval("capture", "first_audio")
            if first == "-":
                first = number("first_ms")
            context = f" exit={row['exit']}" if row.get("exit") in {"voice", "silence", "no_quiet_gap", "session_lost", "session_limit"} else ""
            if "search_start" in row or "search_end" in row:
                label = SEARCH_OUTCOMES.get(row.get("search_outcome", ""), "unknown")
                context += (f" search={label} search_ms={interval('search_start', 'search_end', clamp=False)}"
                            f" useful_play_ms={interval('capture', 'useful_play', clamp=False)}")
            if action != "none" or "volume" in row:
                # The volume event logs the selected transition, not physical
                # output or the completion of persistence.
                change += f" action_decision_ms={interval('capture', 'volume', clamp=False)}"
            if "output_ack_timeout" in row:
                context += " ack_timeout=1"
            if "sync_ms" in row:
                context += f" sync_ms={number('sync_ms')}"
            if "mute_us" in row:
                mute = row.get("mute", "")
                outcome = (f"mute={mute}" if mute in {"already_silent", "amplifier_off", "failed"}
                           else f"pa_off={number('pa_off')}")  # Older firmware used a boolean.
                context += (f" {outcome} mute_us={number('mute_us')}"
                            f" cut_ms={number('cut_ms')}/{number('received_ms')} cancel={number('cancel')}")
            print(f"#{turn} {result}{context} asr={hint} tool={action}{change}"
                  f" link={row.get('connection', '-')} wait_ms={interval('capture', 'configured')}"
                  f" lead_ms={interval('first_append', 'capture')}"
                  f" upload_ms={interval('upload_start', 'uploaded')} tail_ms={interval('capture', 'commit')}"
                  f" drops={number('dma')}/{number('queue')} first_ms={first}"
                  f" play_ms={number('play_ms')} stream={stream}"
                  f" gap_ms={number('max_write_gap_ms')} output_pcm_ms={number('output_pcm_ms')}"
                  f" min_ram_since_boot={number('min_ram')}" + (" CHECK_INTENT" if mismatch else ""))
            active.pop(turn)
    for turn in active:
        print(f"#{turn} incomplete")
    return 0 if count else 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    raise SystemExit(report(parser.parse_args().log))
