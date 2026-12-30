"""Local integration checks. Uses temporary save data and a short-lived fake emulator."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def send(command, code=0, **fields):
    request = dict(v=1, id="smoke", command=command, **fields)
    proc = subprocess.run([hub], input=json.dumps(request) + "\n", text=True,
                          capture_output=True, encoding="utf-8", timeout=30)
    assert proc.returncode == code, (proc.returncode, proc.stdout, proc.stderr)
    events = [json.loads(line) for line in proc.stdout.splitlines()]
    assert events and all(e["id"] == "smoke" and e["v"] == 1 for e in events)
    return events


source = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(dir=source.parent.parent) as tmp:
    root = Path(tmp)
    hub = root / source.name
    shutil.copy2(source, hub)
    os.environ["PATH"] = str(source.parent) + os.pathsep + os.environ["PATH"]
    os.environ["QT_PLUGIN_PATH"] = str(source.parent)
    emulator = root / ("kyty_emulator.exe" if os.name == "nt" else "kyty_emulator")
    # The stand-in only emits markers. No game binary is executed.
    shutil.copy2(Path(sys.argv[2]).resolve(), emulator)
    title = "PPSA12345"
    game = root / "Game with spaces"
    (game / "sce_sys").mkdir(parents=True)
    (game / "sce_sys/param.json").write_text(json.dumps({"titleId": title}))
    assert send("bogus", 2)[0]["event"] == "error"
    assert send("capabilities")[0]["devices"]
    assert not send("check", 2, game=str(game))[0]["ok"]
    (game / "eboot.bin").write_bytes(b"not an executable")
    assert "Invalid" in str(send("check", 2, game=str(game)))
    (game / "eboot.bin").write_bytes(b"\x7fELF" + bytes(64))
    assert not send("check", 2, game=str(game), gpu=9999)[0]["ok"]
    save = root / "_SaveData" / title / "profile"
    save.parent.mkdir(parents=True)
    save.write_bytes(b"original")
    events = send("launch", game=str(game), fullscreen=True)
    assert [e["event"] for e in events][:3] == ["check", "started", "progress"]
    assert events[-1]["presented"] and events[-1]["ok"]
    assert "fullscreen=true" in Path(events[-1]["log"]).read_text()
    snapshots = send("saves", title=title)[0]["snapshots"]
    assert len(snapshots) == 1
    save.write_bytes(b"changed")
    send("restore", 2, title=title, snapshot=snapshots[0])
    assert save.read_bytes() == b"changed"
    send("restore", title=title, snapshot=snapshots[0], confirm=True)
    assert save.read_bytes() == b"original"
    assert send("boot", game=str(game), seconds=4)[-1]["presented"]
    os.environ["KYTY_TEST_BLANK"] = "1"
    blank = send("boot", 3, game=str(game), seconds=4)[-1]
    assert blank["regression"] and blank["outcome"] == "no-game-frame"
    del os.environ["KYTY_TEST_BLANK"]
    assert send("boot", game=str(game), seconds=4)[-1]["guestFlip"]
    os.environ["KYTY_TEST_FAIL"] = "1"
    failure = send("boot", 3, game=str(game), seconds=4)[-1]
    assert failure["regression"] and failure["outcome"] == "failed"
    assert save.read_bytes() == b"original"
    assert len(send("saves", title=title)[0]["snapshots"]) == 2
    print("PASS: protocol, Vulkan selection, validation, live launch, saves and regression history")
