"""Check that the packaged beta controls match the actual INI reader."""
from configparser import ConfigParser
from pathlib import Path
import json
import re

root = Path(__file__).resolve().parents[1]
folder = root / "package/MCM/Config/TogetherSync"
cfg = ConfigParser()
cfg.optionxform = str
cfg.read(folder / "settings.ini")
page = next(p for p in json.loads((folder / "config.json").read_text())["pages"]
            if p["pageDisplayName"] == "Beta")
keys = [c["id"] for c in page["content"] if c.get("type") == "toggle"]
assert len(set(keys)) == len(keys)
assert set(keys) == {k + ":Beta" for k in cfg["Beta"] if k.startswith("b")}
source = (root / "src/Settings.cpp").read_text()
assert set(re.findall(r'Read\(p, L"Beta", L"(\w+)"', source)) == set(cfg["Beta"])
assert {k for k,v in cfg["Beta"].items() if v=="1"} == {"bLiveMotion","bDiagnostics","bNativeFirst","bSeats","bCorpses","bDialogue"}
assert all(v=="" for k,v in cfg["Beta"].items() if k.startswith("s"))
print("Beta settings passed:", len(keys), "switches")
