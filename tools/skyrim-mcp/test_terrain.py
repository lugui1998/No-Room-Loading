"""Capture terrain immediately after outdoor door trips and after it settles.

Use separate output directories for the vanilla and prepared builds. Each run
launches an owned disposable game session and quits it when finished.
"""

import argparse
import asyncio
import base64
import json
import sys
import time
import traceback
from pathlib import Path

from mcp import ClientSession
from mcp.client.stdio import stdio_client

from run_tool import connection
from test_door_coverage import GATE_DOOR, GATE_RETURN, SHOP_DOOR, nearby_door, wait_for_prepared
from test_transition import cell, tool


async def state_without_survival_prompt(session):
    state = await tool(session, "get_state")
    if "MessageBoxMenu" in state.get("menus", []):
        answer = await tool(session, "answer_message", text="Enable Survival Mode?", button="No")
        if not answer.get("answered"):
            raise RuntimeError(f"Unexpected message box during terrain test: {state['menus']}")
    return state


async def wait_state(session, condition, description, timeout=60):
    deadline = time.monotonic() + timeout
    latest = {}
    while time.monotonic() < deadline:
        latest = await state_without_survival_prompt(session)
        if condition(latest):
            return latest
        await asyncio.sleep(0.08)
    raise RuntimeError(f"Timed out waiting for {description}: {json.dumps(latest)}")


async def screenshot(session, path):
    result = await session.call_tool("screenshot", {"max_width": 3440})
    if result.isError:
        raise RuntimeError(f"Screenshot failed: {result.content}")
    image = next((item for item in result.content if item.type == "image"), None)
    if image is None:
        raise RuntimeError("Screenshot did not return an image")
    path.write_bytes(base64.b64decode(image.data))
    return str(path)


async def capture(session, output, label, phase, has_terrain):
    state = await state_without_survival_prompt(session)
    image = await screenshot(session, output / f"{label}-{phase}.jpg")
    terrain = await tool(session, "terrain_grid") if has_terrain else None
    objects = await tool(session, "scene_objects") if label.startswith("college") and not cell(state).get("interior") else None
    return {"image": image, "state": state, "terrain": terrain, "scenery": objects}


async def route(session, output, label, door, expect, has_terrain, destination):
    print(f"Checking {label}", file=sys.stderr, flush=True)
    if expect == "prepared":
        before, prepared = await wait_for_prepared(session, door, label)
    else:
        before = await tool(session, "no_room_loading")
        prepared = None
    origin = await state_without_survival_prompt(session)
    await wait_state(session, lambda state: state.get("inGame") and not state.get("faderActive"),
                     "free controls before activation")
    started = time.monotonic()
    result = await tool(session, "activate", ref=door["id"], wait_for_load=False)
    if not result["result"].get("activated"):
        raise RuntimeError(f"{label} failed to activate: {result['result']}")
    arrival = await wait_state(session, lambda state: state.get("inGame") and destination(state, origin),
                               f"{label} arrival")
    await wait_state(session, lambda state: not state.get("faderActive") and not state.get("loading"),
                     f"{label} fade to finish")
    arrival_observed = round((time.monotonic() - started) * 1000, 1)
    after = await tool(session, "no_room_loading")
    opens = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    trip = after.get("lastPreparedTrip") or {}
    if expect == "prepared":
        if opens or not trip.get("arrived") or not (after.get("lastDoorUse") or {}).get("prepared"):
            raise RuntimeError(f"{label} did not use the prepared path: opens={opens}, status={after}")
    elif opens < 1:
        raise RuntimeError(f"{label} did not open the expected vanilla loading menu: {after}")

    immediate = await capture(session, output, label, "immediate", has_terrain)
    await asyncio.sleep(4)
    settled = await capture(session, output, label, "settled", has_terrain)
    return {
        "door": door["id"], "source": cell(origin), "destination": cell(arrival),
        "prepared": prepared, "loadingMenuOpens": opens,
        "arrivalObservedMs": arrival_observed,
        "trip": trip, "immediate": immediate, "settled": settled,
    }


async def college_routes(session, output, expect, has_terrain, report):
    await tool(session, "place_go", name="winterhold-yard-trapdoor")
    await tool(session, "console", command="set gamehour to 12")
    await tool(session, "console", command="fw 10a240")
    trapdoor = await nearby_door(session, "00058244")
    target = trapdoor["teleport"]["cell"]["id"]
    report["routes"]["midden_entry"] = await route(
        session, output, "midden-entry", trapdoor, expect, has_terrain,
        lambda state, _: cell(state).get("id") == target)
    ladder = await nearby_door(session, trapdoor["teleport"]["linkedDoor"].upper())
    report["routes"]["college_ladder"] = await route(
        session, output, "college-ladder", ladder, expect, has_terrain,
        lambda state, _: cell(state).get("editorId") == "WinterholdCollegeExterior")

    await tool(session, "place_go", name="winterhold-elements-arcanaeum-door")
    nearby = await tool(session, "refs_near", kind="doors", radius=4500, limit=100)
    exit_door = next((door for door in nearby["refs"] if (door.get("teleport") or {}).get("worldspace") and
                      not door.get("locked")), None)
    if exit_door is None:
        raise RuntimeError("The Hall of the Elements courtyard exit was unavailable")
    await tool(session, "move_to", pos=exit_door["pos"])
    report["routes"]["college_hall"] = await route(
        session, output, "college-hall", exit_door, expect, has_terrain,
        lambda state, _: cell(state).get("editorId") == "WinterholdCollegeExterior")


async def run(expect, output, launch_timeout, college_only):
    async with stdio_client(connection()) as streams:
        async with ClientSession(*streams) as session:
            await session.initialize()
            available = {entry.name for entry in (await session.list_tools()).tools}
            has_terrain = "terrain_grid" in available
            if (await tool(session, "game_status"))["running"]:
                raise RuntimeError("Skyrim is already running; use a separate owned test session")
            pid = None
            report = {"expectedPath": expect, "terrainGridAvailable": has_terrain, "routes": {}}
            try:
                launch = await tool(session, "game_launch", background_mode=False, timeout_seconds=launch_timeout)
                if launch.get("error"):
                    raise RuntimeError(launch["error"])
                pid = (await tool(session, "game_status"))["pid"]
                if not pid:
                    raise RuntimeError("No owned Skyrim process was found")
                if college_only:
                    await college_routes(session, output, expect, has_terrain, report)
                    return report
                await tool(session, "place_go", name="whiterun-gate-inside-looking-out")
                await tool(session, "console", command="set gamehour to 12")
                await tool(session, "console", command="fw 10a240")
                await state_without_survival_prompt(session)
                gate = await nearby_door(session, GATE_DOOR)

                def changed_world(state, origin):
                    return cell(state).get("interior") is False and (state.get("player") or {}).get("worldspace") != (
                        origin.get("player") or {}).get("worldspace")

                report["routes"]["gate_out"] = await route(
                    session, output, "gate-out", gate, expect, has_terrain, changed_world)
                report["routes"]["gate_in"] = await route(
                    session, output, "gate-in", await nearby_door(session, GATE_RETURN),
                    expect, has_terrain, changed_world)

                await tool(session, "place_go", name="belethors-front-user")
                await state_without_survival_prompt(session)
                entrance = await nearby_door(session, SHOP_DOOR)
                target = entrance["teleport"]
                room_id = (target.get("cell") or {}).get("id")
                if not room_id:
                    raise RuntimeError(f"Belethor's linked interior was unavailable: {entrance}")
                report["routes"]["shop_entry"] = await route(
                    session, output, "shop-entry", entrance, expect, has_terrain,
                    lambda state, _: cell(state).get("id") == room_id)
                exit_door = await nearby_door(session, target["linkedDoor"].upper())
                await tool(session, "move_to", pos=exit_door["pos"])
                report["routes"]["shop_exit"] = await route(
                    session, output, "shop-exit", exit_door, expect, has_terrain,
                    lambda state, _: cell(state).get("interior") is False)
                return report
            finally:
                (output / "report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
                if pid and (await tool(session, "game_status"))["pid"] == pid:
                    await tool(session, "game_quit", timeout_seconds=15)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--expect", choices=["vanilla", "prepared"], required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--launch-timeout", type=float, default=180)
    parser.add_argument("--college-only", action="store_true", help="compare the courtyard after exiting the Midden and the Hall of the Elements")
    options = parser.parse_args()
    output = options.output.resolve()
    if output.exists() and any(output.iterdir()):
        parser.error(f"output directory is not empty: {output}")
    output.mkdir(parents=True, exist_ok=True)
    try:
        print(json.dumps(asyncio.run(run(options.expect, output, options.launch_timeout, options.college_only)), indent=2))
    except Exception:
        traceback.print_exc()
        sys.exit(1)
