"""Apply the KyTy panel to a disposable EmuHub Desktop 0.1.4 source copy."""
import argparse
import json
from pathlib import Path
import shutil

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("copy", type=Path)
parser.add_argument("--local-preview", action="store_true", help="Open only local settings, without the portal")
args = parser.parse_args()
host = args.copy.resolve()
here = Path(__file__).resolve().parent
if json.loads((host / "package.json").read_text())["version"] != "0.1.4":
    raise SystemExit("Requires EmuHub Desktop 0.1.4")
changes = {}


def replace(file, old, new):
    path = host / file
    text = changes.get(path, path.read_text(encoding="utf-8"))
    if text.count(old) != 1:
        raise SystemExit(f"Unexpected source or patch already applied: {path} ({old})")
    changes[path] = text.replace(old, new)


replace("src/App.tsx", "const TABS:", 'import { Kyty } from "./Kyty";\n\nconst TABS:')
replace("src/App.tsx", '      <ToggleRow\n        label="Best available provider"',
        '      <Kyty />\n      <ToggleRow\n        label="Best available provider"')
replace("src-tauri/src/lib.rs", "mod vita_save_bundle;", "mod kyty;\nmod vita_save_bundle;")
replace("src-tauri/src/lib.rs", "tauri::generate_handler![", "tauri::generate_handler![\n            kyty::kyty_request,")
replace("src-tauri/build.rs", '"read_preferences",', '"kyty_request",\n                "read_preferences",')
replace("src-tauri/capabilities/settings.json", '"core:default",', '"core:default",\n    "allow-kyty-request",')
if args.local_preview:
    config = host / "src-tauri/tauri.conf.json"
    data = json.loads(config.read_text())
    data["identifier"] += ".kytypreview"
    data["app"]["windows"] = [dict(w, visible=True, title="EmuHub Desktop - KyTy")
                              for w in data["app"]["windows"] if w["label"] == "desktop-settings"]
    data["bundle"]["resources"] = []
    changes[config] = json.dumps(data, indent=2)
    replace("src-tauri/src/lib.rs", "api.prevent_close();\n                    let _ = window.hide();",
            "let _ = api;\n                    window.app_handle().exit(0);")
    replace("src/App.tsx", 'useState<SettingsTab>("connection")', 'useState<SettingsTab>("providers")')
for src, dst in [("kyty.rs", "src-tauri/src"), ("Kyty.tsx", "src")]:
    shutil.copyfile(here / src, host / dst / src)
for path, text in changes.items():
    path.write_text(text, encoding="utf-8")
