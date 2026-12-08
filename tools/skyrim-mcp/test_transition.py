"""Exercise No Room Loading through one owned Skyrim and MCP session."""

import argparse
import asyncio
import json
import math
import sys
import time
import traceback
from typing import Any

from mcp import ClientSession
from mcp.client.stdio import stdio_client

from run_tool import connection

PALACE = "WindhelmPalaceoftheKings"
UPSTAIRS_DOOR = "000C0E0E"
UPSTAIRS_PLACE = "windhelm-palace-upstairs-door"


async def tool(session: ClientSession, tool_name: str, **arguments: Any) -> dict:
    result = await session.call_tool(tool_name, arguments)
    if result.isError:
        detail = " ".join(getattr(item, "text", "") for item in result.content)
        raise RuntimeError(f"{tool_name}: {detail}")
    if result.structuredContent is None:
        raise RuntimeError(f"{tool_name} returned no structured result")
    return result.structuredContent


async def wait_for(session: ClientSession, name: str, accepts, timeout: float, description: str) -> dict:
    deadline = time.monotonic() + timeout
    result = {}
    while time.monotonic() < deadline:
        result = await tool(session, name)
        if result.get("error"):
            raise RuntimeError(f"{name} while waiting for {description}: {result['error']}")
        if accepts(result):
            return result
        await asyncio.sleep(0.25)
    raise RuntimeError(f"Timed out waiting for {description}. Latest {name}: {json.dumps(result)}")


def cell(state: dict) -> dict:
    return (state.get("player") or {}).get("cell") or {}


async def enter_palace(session: ClientSession) -> None:
    await tool(session, "console", command=f"coc {PALACE}")
    await wait_for(session, "get_state", lambda state: state.get("inGame") and cell(state).get("editorId") == PALACE,
                   45, "the Palace of the Kings")


async def sample_after_arrival(session: ClientSession, destination, started: float) -> dict:
    """Sample the game's state and attempt movement after reaching the requested cell.

    Times include the MCP activate call's own 200 ms wait and bridge round trips.
    A lack of displacement can also mean that the arrival marker faces an obstacle.
    """
    arrival = await wait_for(session, "get_state", lambda state: state.get("inGame") and destination(cell(state)),
                             45, "the door destination")
    arrived_ms = (time.monotonic() - started) * 1000
    player = arrival.get("player") or {}
    origin = player.get("pos")
    if not origin:
        return {"arrivalObservedMs": round(arrived_ms, 1), "movement": "position unavailable"}

    heading = math.radians(player.get("headingDeg", 0))
    target = [origin[0] + 300 * math.sin(heading), origin[1] + 300 * math.cos(heading), origin[2]]
    movement_started = time.monotonic()
    samples = []
    try:
        await tool(session, "walk_to", pos=target, stop_distance=15, timeout_seconds=4, wait=False)
        deadline = movement_started + 1.5
        while time.monotonic() < deadline:
            state = await tool(session, "get_state")
            point = (state.get("player") or {}).get("pos")
            displacement = math.dist(origin[:2], point[:2]) if point else None
            samples.append({
                "afterActivationMs": round((time.monotonic() - started) * 1000, 1),
                "afterMovementRequestMs": round((time.monotonic() - movement_started) * 1000, 1),
                "distance": round(displacement, 2) if displacement is not None else None,
                "moving": (state.get("player") or {}).get("moving"),
                "controls": state.get("controls"),
                "loading": state.get("loading"),
                "fader": state.get("fader"),
                "faderActive": state.get("faderActive"),
                "paused": state.get("paused"),
            })
            await asyncio.sleep(0.1)
    finally:
        await tool(session, "walk_stop")
    first_move = next((sample["afterMovementRequestMs"] for sample in samples
                       if sample["distance"] is not None and sample["distance"] >= 3), None)
    return {
        "arrivalObservedMs": round(arrived_ms, 1),
        "firstDisplacementAfterMovementRequestMs": first_move,
        "samples": samples,
    }


async def exercise_ready_door(session: ClientSession) -> dict:
    await tool(session, "place_go", name=UPSTAIRS_PLACE)
    nearby = await tool(session, "refs_near", kind="doors", radius=900, limit=30)
    door = next((ref for ref in nearby["refs"] if ref["id"].upper() == UPSTAIRS_DOOR), None)
    dest = ((door or {}).get("teleport") or {}).get("cell") or {}
    if not dest.get("interior") or not dest.get("id"):
        raise RuntimeError(f"{UPSTAIRS_DOOR} did not expose its expected interior destination: {door}")

    def destination_ready(status):
        if "preparedDestinations" in status:
            return any(item.get("ready") and item.get("cell") == dest["id"]
                       for item in status["preparedDestinations"])
        return status.get("ready") and status.get("preparedCell") == dest["id"]

    before = await wait_for(session, "no_room_loading",
                            destination_ready,
                            30, f"prepared destination {dest['id']}")
    await wait_for(session, "get_state", lambda state: not state.get("faderActive"),
                   5, "the previous fade to finish")
    await tool(session, "transition_brightness", record=True)
    try:
        await asyncio.sleep(0.1)
        started = time.monotonic()
        result = await tool(session, "activate", ref=UPSTAIRS_DOOR, wait_for_load=False)
        if not result["result"].get("activated"):
            raise RuntimeError(f"The ready interior door declined activation: {result['result']}")
        timing = await sample_after_arrival(session, lambda arrived: arrived.get("id") == dest["id"], started)
    finally:
        frames = (await tool(session, "transition_brightness", record=False))["frames"]
    after = await tool(session, "no_room_loading")
    trip = after.get("lastPreparedTrip") or {}
    if not trip.get("arrived") or trip.get("cell") != dest["id"]:
        raise RuntimeError(f"No prepared trip arrived in {dest['id']}: {after}")
    if trip.get("fadeCompleted") is False:
        raise RuntimeError(f"The native fade did not finish before the handoff: {trip}")
    difference = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    if difference:
        raise RuntimeError(f"Prepared door opened the loading menu {difference} time(s)")
    darkest = min(range(len(frames)), key=lambda index: frames[index][2]) if frames else 0
    return {"door": UPSTAIRS_DOOR, "destination": dest, "loadingMenuOpens": difference,
            "preparedTripMs": trip["elapsedMs"], "fadeOutMs": trip.get("fadeOutMs"),
            "brightnessAroundDarkestFrame": [frame[2] for frame in frames[max(0, darkest - 8):darkest + 12]],
            "timing": timing}


async def exercise_exterior_door(session: ClientSession) -> dict:
    await enter_palace(session)
    nearby = await tool(session, "refs_near", kind="doors", radius=12000, limit=100)
    door = next((ref for ref in nearby["refs"] if exterior_target(ref)), None)
    if door is None:
        raise RuntimeError("No exterior load door was found in the Palace of the Kings")
    await tool(session, "move_to", pos=door["pos"])
    before = await tool(session, "no_room_loading")
    started = time.monotonic()
    result = await tool(session, "activate", ref=door["id"], wait_for_load=False)
    if not result["result"].get("activated"):
        raise RuntimeError(f"The exterior door declined activation: {result['result']}")
    timing = await sample_after_arrival(session, lambda arrived: arrived.get("interior") is False, started)
    arrival = await tool(session, "get_state")
    after = await tool(session, "no_room_loading")
    difference = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    if difference < 1 or after["lastPreparedTrip"] != before["lastPreparedTrip"]:
        raise RuntimeError(f"Exterior door did not use the standard loading path: menu opens={difference}, status={after}")
    return {"door": door["id"], "destination": cell(arrival), "loadingMenuOpens": difference, "timing": timing}


def exterior_target(ref: dict) -> bool:
    target = ref.get("teleport") or {}
    destination = target.get("cell") or {}
    return bool(target.get("linkedDoor") and (destination.get("interior") is False if destination else target.get("worldspace")))


async def run(save: str | None, launch_timeout: float, check_exterior: bool) -> dict:
    async with stdio_client(connection()) as (incoming, outgoing):
        async with ClientSession(incoming, outgoing) as session:
            await session.initialize()
            if (await tool(session, "game_status"))["running"]:
                raise RuntimeError("Skyrim is already running. This check uses its own launch.")
            pid = None
            try:
                options: dict[str, Any] = {"background_mode": False, "timeout_seconds": launch_timeout}
                if save:
                    options["save"] = save
                launch = await tool(session, "game_launch", **options)
                if launch.get("error"):
                    raise RuntimeError(launch["error"])
                pid = (await tool(session, "game_status"))["pid"]
                if not pid:
                    raise RuntimeError("No owned Skyrim process was found after launch")
                status = await tool(session, "no_room_loading")
                if not status["active"]:
                    raise RuntimeError(f"No Room Loading did not install its hooks: {status}")
                await enter_palace(session)
                report = {"preparedInterior": await exercise_ready_door(session)}
                if check_exterior:
                    report["exteriorFallback"] = await exercise_exterior_door(session)
                return report
            finally:
                if pid and (await tool(session, "game_status"))["pid"] == pid:
                    await tool(session, "game_quit", timeout_seconds=15)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--save", help="existing test save to load before the console travel, without .ess")
    parser.add_argument("--launch-timeout", type=float, default=180)
    parser.add_argument("--skip-exterior", action="store_true")
    args = parser.parse_args()
    try:
        print(json.dumps(asyncio.run(run(args.save, args.launch_timeout, not args.skip_exterior)), indent=2))
    except Exception:
        traceback.print_exc()
        sys.exit(1)
