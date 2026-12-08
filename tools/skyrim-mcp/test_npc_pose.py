"""Capture NPC skeleton poses across the same Whiterun-to-Belethor transition.

Use --label vanilla with the plugin disabled, then run the deployed and candidate
builds with distinct labels and output paths. Each invocation creates and closes
its own disposable game session. Relative pelvis and head heights are reported
in game units from the NPC's lowest foot. World-space heights remain in the raw
trace so comparisons can account for floors and animation.
"""

import argparse
import asyncio
import json
import statistics
import sys
import time
import traceback
from collections import defaultdict
from pathlib import Path

from mcp import ClientSession
from mcp.client.stdio import stdio_client

from run_tool import connection
from test_door_coverage import SHOP_DOOR, nearby_door, wait_for_prepared
from test_terrain import state_without_survival_prompt, wait_state
from test_transition import cell, tool


def actor_heights(actor):
    feet = actor.get("feetZ")
    if not isinstance(feet, (int, float)):
        return None
    values = {}
    for bone in ("pelvisZ", "headZ", "rootZ"):
        coordinate = actor.get(bone)
        values[bone[:-1] + "AboveFeet"] = (
            round(coordinate - feet, 3) if isinstance(coordinate, (int, float)) else None
        )
    return values


def summarize(trace, destination_cell):
    frames = trace.get("frames", [])
    arrival = next((index for index, frame in enumerate(frames)
                    if str(frame.get("cell", "")).upper() == destination_cell.upper()), None)
    if arrival is None:
        return {"arrivalFrame": None, "destinationFrames": 0, "actors": []}
    destination_frames = frames[arrival:]
    arrival_time = destination_frames[0]["t"]
    first_visible = next((frame["t"] - arrival_time for frame in destination_frames
                          if isinstance(frame.get("opacity"), (int, float)) and frame["opacity"] < 0.95), None)
    first_clear = next((frame["t"] - arrival_time for frame in destination_frames
                        if isinstance(frame.get("opacity"), (int, float)) and frame["opacity"] <= 0.01), None)
    def intermediate_opacities(samples):
        return len({frame["opacity"] for frame in samples
                    if isinstance(frame.get("opacity"), (int, float)) and 0.01 < frame["opacity"] < 0.99})

    movement_ready = next((frame["t"] - arrival_time for frame in destination_frames
                           if frame.get("movementEnabled")), None)
    samples = defaultdict(list)
    for frame in destination_frames:
        if str(frame.get("cell", "")).upper() != destination_cell.upper():
            continue
        for actor in frame.get("actors", []):
            heights = actor_heights(actor)
            if actor.get("id") and heights:
                samples[actor["id"]].append({
                    "t": frame.get("t"),
                    "fade": frame.get("fade"),
                    "opacity": frame.get("opacity"),
                    "poseReady": actor.get("poseReady"),
                    "sneaking": actor.get("sneaking"),
                    **heights,
                })
    actors = []
    for actor_id, values in samples.items():
        valid = [sample for sample in values if sample["poseReady"]]
        if not valid:
            actors.append({"id": actor_id, "sampleCount": len(values), "poseReadyCount": 0})
            continue
        last = valid[-min(20, len(valid)):]
        metrics = {}
        for key in ("pelvisAboveFeet", "headAboveFeet", "rootAboveFeet"):
            measured = [sample[key] for sample in valid if sample[key] is not None]
            baseline = [sample[key] for sample in last if sample[key] is not None]
            if measured and baseline:
                steady = statistics.median(baseline)
                metrics[key] = {
                    "first": measured[0],
                    "minimum": min(measured),
                    "maximum": max(measured),
                    "settledMedian": round(steady, 3),
                    "firstMinusSettled": round(measured[0] - steady, 3),
                    "minimumMinusSettled": round(min(measured) - steady, 3),
                }
        actors.append({
            "id": actor_id, "sampleCount": len(values), "poseReadyCount": len(valid),
            "firstReady": valid[0], "lastReady": valid[-1], "heightMetrics": metrics,
        })
    return {"arrivalFrame": arrival, "destinationFrames": len(destination_frames), "actors": actors,
            "firstVisibleAfterArrivalMs": first_visible, "movementEnabledAfterArrivalMs": movement_ready,
            "fade": {"opacityOnArrival": destination_frames[0].get("opacity"),
                     "fadeOutSteps": intermediate_opacities(frames[:arrival]),
                     "fadeInSteps": intermediate_opacities(destination_frames),
                     "firstClearAfterArrivalMs": first_clear}}


async def run(label, output, launch_timeout, direction):
    report = {"label": label, "fixture": direction, "traceUnit": None}
    vanilla = label.startswith("vanilla")
    async with stdio_client(connection()) as streams:
        async with ClientSession(*streams) as session:
            await session.initialize()
            names = {entry.name for entry in (await session.list_tools()).tools}
            if "actor_pose_trace" not in names:
                raise RuntimeError("This diagnostic build does not expose actor_pose_trace")
            if (await tool(session, "game_status"))["running"]:
                raise RuntimeError("Skyrim is already running; use a separate owned test session")
            pid = None
            recording = False
            try:
                launched = await tool(session, "game_launch", background_mode=False, timeout_seconds=launch_timeout)
                if launched.get("error"):
                    raise RuntimeError(launched["error"])
                pid = (await tool(session, "game_status"))["pid"]
                if not pid:
                    raise RuntimeError("No owned Skyrim process was found")
                if direction == "cold-exit":
                    await tool(session, "console", command="coc WhiterunBelethorsGeneralGoods")
                    await wait_state(session, lambda state: cell(state).get("editorId") == "WhiterunBelethorsGeneralGoods",
                                     "a new session inside Belethor's", 60)
                else:
                    await tool(session, "place_go", name="belethors-front-user")
                await tool(session, "console", command="set gamehour to 12")
                await asyncio.sleep(1)
                await state_without_survival_prompt(session)
                door = await nearby_door(session, "00016607" if direction == "cold-exit" else SHOP_DOOR)
                shop_cell = (cell(await tool(session, "get_state")).get("id") if direction == "cold-exit" else
                             ((door.get("teleport") or {}).get("cell") or {}).get("id"))
                if not shop_cell:
                    raise RuntimeError(f"Shop destination unavailable: {door}")
                if direction == "exit":
                    entrance = await tool(session, "activate", ref=SHOP_DOOR, wait_for_load=False)
                    if not entrance["result"].get("activated"):
                        raise RuntimeError(f"Could not enter Belethor's for the exit observation: {entrance}")
                    await wait_state(session, lambda state: cell(state).get("id") == shop_cell,
                                     "initial entry into Belethor's", 60)
                    door = await nearby_door(session, door["teleport"]["linkedDoor"].upper())
                if direction == "cold-exit":
                    await tool(session, "move_to", pos=door["pos"])
                if vanilla:
                    before = await tool(session, "no_room_loading")
                    if before.get("active"):
                        raise RuntimeError("Vanilla run requires bEnabled=0")
                else:
                    before, prepared = await wait_for_prepared(session, door, "Belethor's")
                    report["prepared"] = prepared
                report["statusBefore"] = before
                await wait_state(session, lambda state: state.get("inGame") and not state.get("faderActive"),
                                 "controls before door activation")
                report["origin"] = await state_without_survival_prompt(session)
                await tool(session, "actor_pose_trace", start=True)
                recording = True
                started = time.monotonic()
                result = await tool(session, "activate", ref=door["id"], wait_for_load=False)
                if not result["result"].get("activated"):
                    raise RuntimeError(f"Door activation failed: {result}")
                arrival = await wait_state(
                    session, lambda state: state.get("inGame") and (
                        cell(state).get("id") == shop_cell if direction == "enter" else
                        cell(state).get("interior") is False and (state.get("player") or {}).get("worldspace") == "0001A26F"
                    ), "arrival at the door destination", 60,
                )
                report["arrivalObservedMs"] = round((time.monotonic() - started) * 1000, 1)
                report["arrival"] = arrival
                # Capture enough destination updates for several standing animations to settle.
                await asyncio.sleep(3)
                report["settled"] = await state_without_survival_prompt(session)
                report["statusAfter"] = await tool(session, "no_room_loading")
                trace = await tool(session, "actor_pose_trace", start=False)
                recording = False
                report["traceUnit"] = trace.get("unit")
                report["trace"] = trace
                report["poseSummary"] = summarize(trace, cell(arrival)["id"])
                opens = report["statusAfter"]["loadingMenuOpens"] - before["loadingMenuOpens"]
                report["loadingMenuOpens"] = opens
                if vanilla:
                    if opens < 1:
                        raise RuntimeError(f"Vanilla door did not open its loading menu: {report['statusAfter']}")
                elif opens or not (report["statusAfter"].get("lastDoorUse") or {}).get("prepared"):
                    raise RuntimeError(f"Prepared door used the normal loading path: {report['statusAfter']}")
                if not report["poseSummary"]["destinationFrames"]:
                    raise RuntimeError("Trace did not capture destination gameplay frames")
                if not vanilla:
                    trip = report["statusAfter"].get("lastPreparedTrip") or {}
                    fade = report["poseSummary"]["fade"]
                    if (trip.get("fadeCompleted") is not True or (fade["opacityOnArrival"] or 0) < 0.99 or
                            fade["fadeOutSteps"] < 2 or fade["fadeInSteps"] < 2 or
                            fade["firstClearAfterArrivalMs"] is None):
                        raise RuntimeError(f"Prepared door did not fade through black: {fade}")
                return report
            finally:
                if recording:
                    try:
                        report["trace"] = await tool(session, "actor_pose_trace", start=False)
                    except Exception as error:
                        report["traceError"] = str(error)
                output.write_text(json.dumps(report, indent=2), encoding="utf-8")
                if pid and (await tool(session, "game_status"))["pid"] == pid:
                    await tool(session, "game_quit", timeout_seconds=15)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--label", required=True, help="vanilla, deployed, or candidate label")
    parser.add_argument("--output", type=Path, required=True, help="new JSON report file")
    parser.add_argument("--launch-timeout", type=float, default=180)
    parser.add_argument("--direction", choices=("enter", "exit", "cold-exit"), default="enter")
    options = parser.parse_args()
    output = options.output.resolve()
    if output.exists():
        parser.error(f"output file already exists: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    try:
        result = asyncio.run(run(options.label, output, options.launch_timeout, options.direction))
        print(json.dumps({key: value for key, value in result.items() if key != "trace"}, indent=2))
    except Exception:
        traceback.print_exc()
        sys.exit(1)
