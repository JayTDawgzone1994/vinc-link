"""Expand the unmodified manual traces, preserving split and concatenated input bytes."""

import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "wire"))
from fixtures import BASE_SHA, array, init, read_vectors, require


def flatten(preconditions, name):
    if name == "none":
        return []
    if name == "beatLimit":
        return flatten(preconditions, "up")
    if name == "dataLimit":
        return flatten(preconditions, "freshB")
    if name not in preconditions:
        return [name]
    return [step for child in preconditions[name] for step in flatten(preconditions, child)]


def generate(path):
    base = read_vectors(path, BASE_SHA, 58)
    frames = base["frames"]
    packets = base["framing"] | frames
    require(len(base["cases"]) == 24, "T case count")
    require(sum(len(c["steps"]) for c in base["cases"]) == 116, "T step count")
    yield array("body836", bytes.fromhex(base["body_hex"]["all836"]))

    traces = []
    defined = set()
    for case in base["cases"]:
        name = case["id"]
        pre = flatten(base["preconditions"], case["pre"])
        steps = [[0, key, "setup"] for key in pre] + case["steps"]
        entries = []
        for ms, key, observation in steps:
            ref = "event"
            if not key.startswith("!"):
                names = key.split("+")
                ref = "p_" + "_plus_".join(names)
                if ref not in defined:
                    defined.add(ref)
                    data = b"".join(bytes.fromhex(packets[n]["wire_hex"]) for n in names)
                    yield array(ref + "_bytes", data)
                    frame = frames.get(names[-1], {})
                    host = "true" if frame.get("dir", "D>H") == "D>H" else "false"
                    session = bytes.fromhex(frame.get("session", ""))
                    payload = bytes.fromhex(frame.get("payload_hex", ""))
                    kind = frame.get("kind", 0)
                    yield (
                        f"constexpr Packet {ref}{{{ref}_bytes, sizeof({ref}_bytes), {host}, "
                        f"{{static_cast<Kind>({kind}), {init(session)}, {frame.get('stream', 0)}u, "
                        f"{frame.get('seq', 0)}u, {len(payload)}, {init(payload)}}}}};"
                    )
            entries.append(f'{{{ms}, "{key}", {json.dumps(observation)}, &{ref}}},')
        yield f"constexpr Step {name}[] = {{"
        yield from entries
        yield "};"
        traces.append(f'{{"{name}", "{case["pre"]}", {name}, {len(pre)}, std::size({name})}},')
    yield "constexpr Trace traces[] = {"
    yield from traces
    yield "};"


if __name__ == "__main__":
    result = "\n".join(generate(Path(sys.argv[1])))
    Path(sys.argv[2]).write_text(result + "\n", encoding="ascii")
