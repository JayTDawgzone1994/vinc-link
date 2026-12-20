"""Keep received and expected wire bytes independent of the C++ implementation."""
import json
import sys
from pathlib import Path

vectors = Path(sys.argv[1])
base = json.loads((vectors / "VINC-Link-Vectors-v0.2.json").read_bytes())
recovery = json.loads((vectors / "VINC-Link-Recovery-v0.2-r1.json").read_bytes())
frames = base["frames"] | recovery["frames"]
lines = ["#pragma once", "namespace trace {"]
used = {step[2] for case in recovery["cases"] for step in case["steps"] if step[2]}
used.update(("open1", "ok1", "A", "B", "hello1", "select1", "ready1", "oldSample2", "C2"))
for name in sorted(used):
    f = frames[name]
    raw = bytes.fromhex(f["wire_hex"])
    lines.append(f"inline constexpr std::uint8_t w_{name}[] = {{ {','.join(map(str,raw))} }};")
    body = bytes.fromhex(f["payload_hex"])[8:] if f["kind"] == 32 else b""
    lines.append(f"inline constexpr std::uint8_t b_{name}[] = {{ {','.join(map(str,body)) or '0'} }};")
    lines.append(f"inline constexpr Packet {name}{{\"{name}\",w_{name},{len(raw)},b_{name},{len(body)},"
                 f"{str(f['dir'] == 'D>H').lower()}}};")
for case in recovery["cases"]:
    lines.append(f"inline constexpr Step s_{case['id']}[] = {{")
    for time, action, frame, _ in case["steps"]:
        ref = "&" + frame if frame else "nullptr"
        lines.append(f'    {{{time},"{action}",{ref}}},')
    lines.append("};")
lines.append("inline constexpr Case cases[] = {")
for c in recovery["cases"]:
    lines.append(f'    {{"{c["id"]}", "{c["mode"]}", "{c["pre"]}", s_{c["id"]}, {len(c["steps"])}}},')
lines += ["};", "}"]
Path(sys.argv[2]).write_text("\n".join(lines) + "\n", encoding="ascii")
