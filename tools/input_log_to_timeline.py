#!/usr/bin/env python3
"""Turns a VENTURE_XR_INPUT_LOG recording into a VENTURE_MOCK_INPUT timeline.

input_log_to_timeline.py LOG.csv OUT.json [--from S] [--to S] [--at S] [--before BASE.json] [--hz 45]
  --from/--to   the part of the recording, in seconds since its first row
  --before      a timeline that loads the save; its events before --at and its watches are kept
  --at          route second at which the recorded part starts (default 0)
Poses are sampled at --hz and interpolated; every change of a button, stick or trigger is kept."""
import argparse, csv, json

BITS = ((1, "thumbstick_click"), (2, "thumbstick_touch"), (4, "primary"), (8, "primary_touch"), (16, "secondary"),
        (32, "secondary_touch"), (64, "menu"), (128, "trigger_touch"), (256, "thumbrest_touch"))
NAMES = {"left": {"primary": "x", "secondary": "y"}, "right": {"primary": "a", "secondary": "b"}}
POSES = ("head", "left_aim", "left_grip", "right_aim", "right_grip")


def rows(path):
    with open(path) as file:
        reader = csv.reader(file)
        header = next(reader)
        for line in reader:
            if len(line) == len(header):  # the last row may be cut off
                yield {k: float(v) for k, v in zip(header, line)}


def pose(row, name):
    return {"position": [row[f"{name}_p{a}"] for a in "xyz"], "orientation": [row[f"{name}_q{a}"] for a in "xyzw"]}


def inputs(row, hand):
    buttons = int(row[f"{hand}_buttons"])
    clamp = lambda v, low: max(low, min(1.0, v))
    out = {"active": bool(row[f"{hand}_active"]), "trigger": clamp(row[f"{hand}_trigger"], 0.0),
           "squeeze": clamp(row[f"{hand}_squeeze"], 0.0),
           "thumbstick": [clamp(row[f"{hand}_stick_x"], -1.0), clamp(row[f"{hand}_stick_y"], -1.0)]}
    for bit, name in BITS:
        member = next((NAMES[hand][k] + name[len(k):] for k in NAMES[hand] if name.startswith(k)), name)
        out[member] = bool(buttons & bit)
    return out


def convert(source, begin=0.0, end=1e300, at=0.0, hz=45.0):
    events, start, last_pose, last = [], None, -1e300, {}
    for row in source:
        if start is None:
            start = row["t_ns"]
        t = (row["t_ns"] - start) / 1e9
        if t < begin or t >= end or not row["focused"]:
            continue
        event = {"time": round(at + t - begin, 4), "pose_interpolation": "linear"}
        for hand in ("left", "right"):
            now = inputs(row, hand)
            if now != last.get(hand):
                event[hand] = dict(now)
                last[hand] = now
        if t - last_pose >= 1 / hz - 0.001 or len(event) > 2:
            last_pose = t
            for i, name in enumerate(POSES):
                if not int(row["valid"]) >> i & 1:
                    continue
                if name == "head":
                    event["head"] = pose(row, name)
                else:
                    hand, kind = name.split("_")
                    event.setdefault(hand, {})[kind] = pose(row, name)
        if len(event) > 2:
            events.append(event)
    return events


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("log")
    p.add_argument("out")
    p.add_argument("--from", dest="begin", type=float, default=0)
    p.add_argument("--to", dest="end", type=float, default=1e300)
    p.add_argument("--at", type=float, default=0)
    p.add_argument("--before")
    p.add_argument("--hz", type=float, default=45)
    a = p.parse_args()
    root = {}
    if a.before:
        with open(a.before) as file:
            root = json.load(file)
    events = convert(rows(a.log), a.begin, a.end, a.at, a.hz)
    root["events"] = [e for e in root.get("events", []) if e["time"] < a.at] + events
    root["description"] = f"recorded input from {a.log}"
    with open(a.out, "w") as file:
        json.dump(root, file)
    print(f"{len(events)} events" + (f", route {events[0]['time']} - {events[-1]['time']} s" if events else ""))


if __name__ == "__main__":
    main()
