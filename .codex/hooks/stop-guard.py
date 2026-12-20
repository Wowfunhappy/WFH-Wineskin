#!/usr/local/bin/python3
"""Run the shared Claude stop policy with Codex's Stop event input."""

import importlib.util
import json
from pathlib import Path
import sys


def load_policy():
    path = Path(__file__).resolve().parents[2] / ".claude/hooks/stop-guard.py"
    spec = importlib.util.spec_from_file_location("shared_stop_guard", path)
    policy = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(policy)
    return policy


def last_message_from_transcript(path):
    last = ""
    with open(path) as transcript:
        for line in transcript:
            try:
                entry = json.loads(line)
            except ValueError:
                continue
            payload = entry.get("payload") or {}
            if (entry.get("type") == "response_item"
                    and payload.get("type") == "message"
                    and payload.get("role") == "assistant"):
                text = "\n".join(
                    part.get("text", "") for part in payload.get("content", [])
                    if part.get("type") in ("output_text", "text")
                )
                if text.strip():
                    last = text
    return last


def main():
    policy = load_policy()
    # Codex's own hook registration controls installation independently of Claude.
    policy.hook_installed = lambda: True
    policy.last_message_from_transcript = last_message_from_transcript
    # Codex reports continuation directly rather than Claude stop_hook_summary rows.
    # The shared policy still checks qualifying replies on every continuation.
    try:
        data = json.load(sys.stdin)
    except ValueError:
        data = {}
    policy.refused_stops_since_last_tool_call = lambda path: int(
        bool(data.get("stop_hook_active"))
    )
    import io
    sys.stdin = io.StringIO(json.dumps(data))
    try:
        policy.main()
    except Exception:
        policy.block(policy.BLOCK_MESSAGE)


if __name__ == "__main__":
    main()
