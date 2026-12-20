"""Check the two frozen inputs, then embed their original wire bytes in the host test."""

from hashlib import sha256
import json
from pathlib import Path
import struct
import sys


BASE = "VINC-Link-Vectors-v0.2.json"
RECOVERY = "VINC-Link-Recovery-v0.2-r1.json"
BASE_SHA = "727cd151e6d586ae65c6a344017ef55e349d3928f5cbbfc414ae8b92f210902d"
RECOVERY_SHA = "0e46400f0da03ef51ae85eda8dc27858e1abc0c43242b788bccd63c1b9930d50"


def require(condition, location):
    if not condition:
        raise ValueError(f"Invalid fixture at {location}")


def read_vectors(path, digest, count):
    data = path.read_bytes().replace(b"\r\n", b"\n")
    require(sha256(data).hexdigest() == digest, f"{path} SHA-256")
    vectors = json.loads(data)
    require(len(vectors["frames"]) == count, f"{path} frame count")
    return vectors


def check_references(base, recovery):
    require(recovery["base"] == BASE and recovery["base_sha256"] == BASE_SHA, "base")
    preconditions = base["preconditions"]
    inputs = set(base["frames"]) | set(base["framing"]) | {"!drop", "!tick", "!query"}

    def check_pre(name, chain=()):
        require(name in preconditions and name not in chain, name)
        steps = preconditions[name]
        if isinstance(steps, list):
            for step in steps:
                if step not in inputs:
                    check_pre(step, (*chain, name))

    for case in base["cases"]:
        check_pre(case["pre"])
        for _, action, _ in case["steps"]:
            require(all(key in inputs for key in action.split("+")), case["id"])
    for case in recovery["cases"]:
        check_pre(case["pre"])
        for _, _, key, _ in case["steps"]:
            if key is not None:
                require(key in recovery["frames"] or key in base["frames"], case["id"])


def crc32c(data):
    value = 0xFFFFFFFF
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
    return value ^ 0xFFFFFFFF


def stuff(raw):
    wire = bytearray(b"\x00")
    for block in raw.split(b"\x00"):
        while len(block) >= 254:
            wire.append(255)
            wire.extend(block[:254])
            block = block[254:]
        wire.append(len(block) + 1)
        wire.extend(block)
    wire.append(0)
    return bytes(wire)


def raw_frame(name, frame):
    payload = bytes.fromhex(frame["payload_hex"])
    header = struct.pack(
        "<2sBBHH16sII", b"VL", 3 if name == "badVersion" else 2, frame["kind"],
        len(payload) + int(name == "badLen"), int(name == "badFlags"),
        bytes.fromhex(frame["session"]), frame["stream"], frame["seq"]
    )
    return header + payload


def init(data):
    return "{" + ",".join(map(str, data)) + "}"


def array(name, data):
    return f"constexpr uint8_t {name}[] = {init(data)};"


def frame_entry(name, frame):
    payload = bytes.fromhex(frame["payload_hex"])
    session = bytes.fromhex(frame["session"])
    kind = frame["kind"]
    host = "true" if frame["dir"] == "D>H" else "false"
    # badSize exceeds the selected route's body length, not the wire limit.
    error = frame.get("reject", "None")
    if name == "maxCorrupt":
        error = "CRC"
    error = {"BodyLength": "None", "SequenceZero": "Sequence"}.get(error, error)
    return (
        f'{{"{name}", wire_{name}, sizeof(wire_{name}), {host}, WireError::{error}, '
        f'{{static_cast<Kind>({kind}), {init(session)}, {frame["stream"]}u, '
        f'{frame["seq"]}u, {len(payload)}, {init(payload)}}}}},'
    )


def mutations():
    # Independent CRC-correct negatives. Offsets are raw byte offsets in r2.
    yield "A", 0, b"?L\x03", "Magic"
    yield "A", 8, bytes(16), "Session"
    yield "A", 24, bytes(4), "Stream"
    yield "A", 4, b"\xff\xff", "Length"
    yield "ready1", 28, b"\x01", "Sequence"
    yield "ready1", 24, b"\x01", "Stream"
    yield "hello1", 8, b"\x01", "Session"
    yield "hello1", 52, bytes(8), "Offer"
    yield "hello1", 62, b"\x02", "Codec"
    yield "select1", 61, b"\x03", "Caps"
    yield "hello1", 64, b"\x7f\x00", "RawLimit"
    yield "select1", 62, b"\x01\x04", "RawLimit"
    yield "hello1", 66, bytes(2), "Streams"
    yield "open1", 32, bytes(8), "Schema"
    yield "open1", 40, b"\xd5\x03", "BodyLimit"
    yield "open1", 42, b"\xff", "PayloadLength"
    for invalid in (b"/", b"//", b".", b"@", b"\x00", b"\x80"):
        yield "open1", 43, invalid, "Topic"
    yield "open1", 54, b"/", "Topic"
    yield "ok1", 40, bytes(4), "Publisher"
    yield "ok1", 52, b"\xd5\x03", "BodyLimit"
    yield "invalid1", 32, b"\x03", "Reason"
    yield "denySchema", 32, b"\x01", "Reason"
    yield "denyCapacity", 33, bytes(8), "Schema"
    yield "exampleData", 3, b"\x03", "ControlLimit"
    yield "ready1", 3, b"\x01", "PayloadLength"


def generate(directory):
    base = read_vectors(directory / BASE, BASE_SHA, 58)
    recovery = read_vectors(directory / RECOVERY, RECOVERY_SHA, 29)
    check_references(base, recovery)
    require(crc32c(b"123456789") == int(base["crc_check"], 16), "CRC check")
    frames = base["frames"] | recovery["frames"]
    require(len(frames) == 87, "duplicate frame name")
    for name, frame in frames.items():
        raw = raw_frame(name, frame)
        crc = crc32c(raw) ^ int(name in {"badCrc", "maxCorrupt"})
        trailer = bytes.fromhex(frame["crc_le"])
        require(trailer == struct.pack("<I", crc), f"{name} CRC")
        wire = bytes.fromhex(frame["wire_hex"])
        require(stuff(raw + trailer) == wire, f"{name} wire")
        yield array(f"wire_{name}", wire)
    yield "constexpr Fixture fixtures[] = {"
    for name, frame in frames.items():
        yield frame_entry(name, frame)
    yield "};"

    require(len(base["framing"]) == 9, "framing")
    for name, segment in base["framing"].items():
        wire = bytes.fromhex(segment["wire_hex"])
        if segment["expect"] == "CobsOnly":
            raw = bytes.fromhex(segment["decoded_hex_byte"]) * segment["repeat"]
            require(stuff(raw) == wire, name)
        yield array(f"segment_{name}", wire)

    negatives = []
    for index, (name, offset, value, error) in enumerate(mutations()):
        raw = bytearray(raw_frame(name, frames[name]))
        raw[offset:offset + len(value)] = value
        wire = stuff(raw + struct.pack("<I", crc32c(raw)))
        yield array(f"bad_{index}", wire)
        host = "true" if frames[name]["dir"] == "D>H" else "false"
        negatives.append(
            f'{{"{name} raw[{offset}]={value.hex()}", bad_{index}, sizeof(bad_{index}), '
            f'{host}, WireError::{error}}},'
        )
    yield "constexpr Negative negatives[] = {"
    yield from negatives
    yield "};"


if __name__ == "__main__":
    output = "\n".join(generate(Path(sys.argv[1])))
    Path(sys.argv[2]).write_text(output + "\n", encoding="ascii")
