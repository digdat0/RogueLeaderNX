"""RL-NX Stage 201: the CONTROLS tab only informs (no button does anything there but L, R, left, right and Minus), its texts fit, and the
pixel font has every character the menu prints (a missing one is drawn as a space: 5007 showed SURE? without its question mark)."""
from pathlib import Path
import re

root = Path(__file__).resolve().parents[2]
menu = (root / "switch/src/menu_switch.cpp").read_text(encoding="utf-8")
paint = (root / "switch/src/menu_paint.h").read_text(encoding="utf-8")
font = {m.replace("\\'", "'") for m in re.findall(r"\{'(\\?.)', \"[01]{15}\"\}", (root / "switch/deko/pixel_font.h").read_text(encoding="utf-8"))} | {" "}
table = menu.split("constexpr Control kControls[] = {", 1)[1].split("\n};", 1)[0]
rows = re.findall(r'\{"([^"]+)", "([^"]+)", "([^"]+)"\}', table)
assert len(rows) == 14 and len({r[0] for r in rows}) == 14
for button, what, more in rows:
    assert len(what) <= 14 and len(more) <= 35, (button, what, more)
    assert len(button) <= 2 or f'"{button}"' in paint, button                  # the painter has a picture for it
poll = menu[menu.index("void pollPad() {"):menu.index("// (gx_bridge.h) once per game frame")]
assert poll.index("if (tab == kTabControls) return;") < poll.index("moveCursor(") < poll.index("rlUpdaterActivate();")
assert "kTabOrder[] = {kTabGame, kTabControls, kTabDebug}" in menu             # RL-NX (Stage202): two tabs; Debug last, it is not always there
state = menu[menu.index("const char* rowName(int r) {"):menu.index("// What the render worker keeps")]
texts = [t for r in rows for t in r[1:]] + [re.sub(r"%[-.*0-9]*[sd]|%%", "", t) for t in re.findall(r'"([^"\n]*)"', re.sub(r"'.'|//.*", "", state))]
for t in texts:
    assert set(t.upper()) <= font, (t, set(t.upper()) - font)
print("stage 201 ok")
