"""Verify a Realtime session on the PC without sending microphone data (websockets 17)."""

import json
from pathlib import Path
import re

from websockets.exceptions import ConnectionClosed, InvalidStatus, WebSocketException
from websockets.sync.client import connect

MODEL = "gpt-realtime-2.1"


def main() -> int:
    path = Path(__file__).resolve().parents[1] / ".env.local"
    if path.is_symlink() or not path.is_file():
        print("Missing local secret file")
        return 2
    match = re.search(r"(?m)^OPENAI_API_KEY=(sk-[A-Za-z0-9_-]{25,})$", path.read_text(encoding="utf-8"))
    if not match:
        print("Invalid key format, no request sent")
        return 2
    try:
        with connect(f"wss://api.openai.com/v1/realtime?model={MODEL}",
                     additional_headers={"Authorization": f"Bearer {match[1]}"},
                     open_timeout=10, close_timeout=2, proxy=None) as ws:
            event = json.loads(ws.recv(timeout=10))
            if event.get("type") == "session.created":
                model = event["session"].get("model", "")
                if model == MODEL or model.startswith(MODEL + "-"):
                    print("session.created", MODEL)
                    return 0
                print("Unexpected model")
                return 1
            code = event.get("error", {}).get("code")
            print("API error", code if isinstance(code, str) and re.fullmatch("[a-z_]{1,60}", code) else "unknown")
    except InvalidStatus as exc:
        print("HTTP", exc.response.status_code)
    except ConnectionClosed as exc:
        print("Closed", exc.rcvd.code if exc.rcvd else "without status")
    except (OSError, WebSocketException, ValueError) as exc:
        print("Connection failed", type(exc).__name__)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
