"""Run explicitly selected titles sequentially. Never auto-launch the entire library."""
import argparse
import json
import subprocess
from pathlib import Path


def request(hub, command, **params):
    payload = json.dumps({"v": 1, "id": command, "command": command, **params})
    process = subprocess.run([hub], input=payload + "\n", stdout=subprocess.PIPE, encoding="utf-8")
    events = [json.loads(line) for line in process.stdout.splitlines()]
    if not events:
        raise RuntimeError(f"Hub returned no events ({process.returncode})")
    return events[-1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hub", type=Path)
    parser.add_argument("titles", nargs="+", help="Exact title IDs from the portable library")
    parser.add_argument("--seconds", type=int, default=30, choices=range(1, 601), metavar="1..600")
    parser.add_argument("--gpu", type=int, default=-1)
    parser.add_argument("--shader-validation", action="store_true")
    args = parser.parse_args()
    games = request(args.hub, "library").get("games", [])
    status = 0
    for title in args.titles:
        matches = [game for game in games if game["title"] == title]
        if len(matches) != 1:
            result = {"title": title, "ok": False, "error": "Missing or ambiguous title"}
        else:
            result = request(args.hub, "boot", game=matches[0]["game"], title=title, gpu=args.gpu,
                             seconds=args.seconds, shaderValidation=args.shader_validation)
        print(json.dumps(result), flush=True)
        if not result.get("ok"):
            status = max(status, 2 if result.get("regression") else 1)
    return status


if __name__ == "__main__":
    raise SystemExit(main())
