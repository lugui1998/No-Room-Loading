"""Verify prepared interior, exterior, and worldspace door trips with Skyrim MCP.

Run only with a test build that reports preparedDestinations. The process uses
an owned temporary character unless --save is supplied. Activation and waiting
times include the MCP transport and the tool's own delay.
"""

import argparse
import asyncio
import json
import math
import sys
import time
import traceback

from mcp import ClientSession
from mcp.client.stdio import stdio_client

from run_tool import connection
from test_transition import UPSTAIRS_DOOR, UPSTAIRS_PLACE, cell, enter_palace, exercise_ready_door, tool, wait_for


SHOP_DOOR = "0001A6F5"
ARCADIA_DOOR = "0001A6F3"
GATE_DOOR = "0001B1F3"
GATE_RETURN = "0001B1F1"
AUTO_DOOR = "0100309C"
GRAYWINTER_EXIT = "00015709"
GRAYWINTER_EXTERIOR = "000095D5"
EMBERSHARD_ENTRANCE = "000B6CCE"
MZINCHALEFT_LIFT = "00058683"
ALFTAND_GREAT_LIFT = "000EF7B8"


def matching_destination(status, door_id, target_id):
    """Find a prepared cell by source door or resolved linked cell."""
    for destination in status.get("preparedDestinations", []):
        doors = destination.get("doors") or []
        if destination.get("door"):
            doors = [*doors, destination["door"]]
        if door_id.upper() in [str(door).upper() for door in doors]:
            return destination
        if target_id and str(destination.get("cell", "")).upper() == target_id.upper():
            return destination
    return None


async def nearby_door(session, door_id, radius=2500):
    nearby = await tool(session, "refs_near", kind="doors", radius=radius, limit=200)
    door = next((row for row in nearby["refs"] if row["id"].upper() == door_id), None)
    if not door:
        raise RuntimeError(f"Door {door_id} is unavailable near this fixture. Nearby doors: {nearby['refs']}")
    target = door.get("teleport") or {}
    if not target.get("linkedDoor"):
        raise RuntimeError(f"Door {door_id} has no loaded teleport target: {door}")
    if door.get("locked"):
        raise RuntimeError(f"Door {door_id} is locked in this test state: {door}")
    return door


async def wait_for_prepared(session, door, description):
    door_id = door["id"].upper()
    target_cell = ((door.get("teleport") or {}).get("cell") or {}).get("id")
    previous = {}
    deadline = time.monotonic() + 75
    while time.monotonic() < deadline:
        state = await tool(session, "get_state")
        if "MessageBoxMenu" in state.get("menus", []):
            answer = await tool(session, "answer_message", text="Enable Survival Mode?", button="No")
            if not answer.get("answered"):
                raise RuntimeError(f"An unexpected dialog paused the game while preparing {description}")
        previous = await tool(session, "no_room_loading")
        if previous.get("error"):
            raise RuntimeError(f"Could not check preload for {description}: {previous['error']}")
        if "preparedDestinations" not in previous:
            raise RuntimeError("This build does not expose the preparedDestinations diagnostic")
        destination = matching_destination(previous, door_id, target_cell)
        if destination and destination.get("ready"):
            return previous, destination
        await asyncio.sleep(0.25)
    raise RuntimeError(
        f"Timed out waiting for {description} ({door_id}, target {target_cell}) to preload. "
        f"Latest status: {json.dumps(previous)}"
    )


def view_angles(camera):
    x, y, z = camera["forward"]
    return math.degrees(math.atan2(x, y)), math.degrees(math.atan2(-z, math.hypot(x, y)))


async def move_view(session, dx, dy):
    await tool(session, "move_mouse", dx=dx, dy=dy)
    await asyncio.sleep(0.13)
    return await tool(session, "game_camera")


async def aim_view(session, camera, yaw, pitch, sensitivity):
    for _ in range(8):
        facing, tilt = view_angles(camera)
        horizontal, vertical = math.remainder(yaw - facing, 360), pitch - tilt
        if abs(horizontal) < 1.5 and abs(vertical) < 1.5:
            return camera
        dx, dy = (max(-300, min(300, round(delta / scale)))
                  for delta, scale in zip((horizontal, vertical), sensitivity))
        camera = await move_view(session, dx, dy)
    return camera


async def approach_door(session, door, reach):
    await tool(session, "game_camera", first_person=True)
    state = await tool(session, "get_state")
    start = state["player"]["pos"]
    x, y, z = door["pos"]
    dx, dy = start[0] - x, start[1] - y
    distance = math.hypot(dx, dy)
    if 0 < distance < reach + 65:
        # A return trip can put the player right in front of the latch. Walk back out first.
        scale = (reach + 125) / distance
        state = await tool(session, "walk_to", pos=[x + dx * scale, y + dy * scale],
                           stop_distance=10, timeout_seconds=5)
        start = state["player"]["pos"]
    state = await tool(session, "walk_to", ref=door["id"], stop_distance=reach, timeout_seconds=10)
    end = state["player"]["pos"]
    walked = math.dist(start[:2], end[:2])
    if walked < 25 or math.hypot(x - end[0], y - end[1]) > reach + 35:
        raise RuntimeError(f"Could not walk up to {door['id']} from {start} to {end} ({state['walk']})")

    camera = await tool(session, "game_camera")
    eye = camera["camera"]
    dx, dy = x - eye[0], y - eye[1]
    bearing = math.degrees(math.atan2(dx, dy))
    prompt = await tool(session, "hud_prompt")
    if prompt.get("target") == door["id"]:
        return {"walkedUnits": round(walked, 1), "prompt": prompt.get("text"), "ref": door["id"]}
    old_yaw, old_pitch = view_angles(camera)
    camera = await move_view(session, 60, 60)
    new_yaw, new_pitch = view_angles(camera)
    sensitivity = (math.remainder(new_yaw - old_yaw, 360) / 60, (new_pitch - old_pitch) / 60)
    if min(map(abs, sensitivity)) < 0.005:
        raise RuntimeError(f"Skyrim did not turn the first-person camera in response to mouse input ({sensitivity})")
    for yaw in (0, -17, 17):
        for height in (65, 25, 0, 105, 150):
            pitch = math.degrees(math.atan2(eye[2] - z - height, math.hypot(dx, dy)))
            camera = await aim_view(session, camera, bearing + yaw, pitch, sensitivity)
            prompt = await tool(session, "hud_prompt")
            if prompt.get("target") == door["id"]:
                return {"walkedUnits": round(walked, 1), "prompt": prompt.get("text"), "ref": door["id"]}
    raise RuntimeError(f"The crosshair could not acquire {door['id']} from {end} (last prompt {prompt})")


async def travel(session, door, expected, description, *, walk_reach=None):
    print(f"Testing {description}", file=sys.stderr)
    before, prepared = await wait_for_prepared(session, door, description)
    origin = await tool(session, "get_state")
    await wait_for(session, "get_state", lambda state: not state.get("faderActive"),
                   10, "the previous fade to finish")
    interaction = await approach_door(session, door, walk_reach) if walk_reach is not None else None
    started = time.monotonic()
    if interaction:
        await tool(session, "press_key", key="e")
    else:
        result = await tool(session, "activate", ref=door["id"], wait_for_load=False)
        if not result["result"].get("activated"):
            raise RuntimeError(f"Could not activate {description}: {result['result']}")
    def entered_or_prompt(state):
        return state.get("inGame") and (expected(state, origin) or state.get("message"))

    arrival = await wait_for(session, "get_state", entered_or_prompt, 60, description)
    if "Enable Survival Mode?" in (arrival.get("message") or {}).get("text", ""):
        await tool(session, "answer_message", text="Enable Survival Mode?", button="No")
        arrival = await wait_for(session, "get_state", entered_or_prompt, 20, description)
    if not expected(arrival, origin):
        raise RuntimeError(f"{description} opened a dialog after pressing E: {arrival['message']}")
    after = await tool(session, "no_room_loading")
    difference = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    trip = after.get("lastPreparedTrip") or {}
    if not (after.get("lastDoorUse") or {}).get("prepared") or not trip.get("arrived"):
        raise RuntimeError(f"{description} fell back to the standard transition: {after}")
    if trip.get("fadeCompleted") is False:
        raise RuntimeError(f"{description} did not finish its fade before the handoff: {trip}")
    if difference:
        raise RuntimeError(f"{description} opened the loading menu {difference} time(s): {after}")
    source = cell(origin)
    arrived = cell(arrival)
    if source.get("id") == arrived.get("id") and (
        (origin.get("player") or {}).get("worldspace") == (arrival.get("player") or {}).get("worldspace")
    ):
        raise RuntimeError(f"{description} did not leave its source cell: {arrived}")
    return {
        "door": door["id"], "prepared": prepared,
        "source": source, "destination": arrived,
        "loadingMenuOpens": difference,
        "arrivalObservedMs": round((time.monotonic() - started) * 1000, 1),
        "handoff": trip, "interaction": interaction,
    }


async def exercise_shop(session):
    await tool(session, "place_go", name="belethors-front-user")
    entrance = await nearby_door(session, SHOP_DOOR)
    target = entrance["teleport"]
    room = target.get("cell") or {}
    if room.get("interior") is not True:
        raise RuntimeError(f"Shop fixture does not lead to an interior: {entrance}")
    room_id = room.get("id")
    inside = await travel(session, entrance, lambda state, _: cell(state).get("id") == room_id,
                          "street to Belethor's")
    exit_door = await nearby_door(session, target["linkedDoor"].upper())
    # Stand at the inside entrance so the reverse destination is in the preload radius.
    await tool(session, "move_to", pos=exit_door["pos"])
    outside = await travel(session, exit_door,
                           lambda state, _: cell(state).get("interior") is False,
                           "Belethor's to the street")
    return {"entrance": inside, "exit": outside}


async def exercise_multiple_destinations(session):
    await tool(session, "place_go", name="whiterun-market-arcadia-mare")
    await tool(session, "console", command="set gamehour to 12")
    await asyncio.sleep(1)
    shop = await nearby_door(session, SHOP_DOOR)
    arcadia = await nearby_door(session, ARCADIA_DOOR)
    _, first = await wait_for_prepared(session, shop, "Belethor's at the market")
    status, second = await wait_for_prepared(session, arcadia, "Arcadia's at the market")
    first_again = matching_destination(status, SHOP_DOOR,
                                       ((shop["teleport"].get("cell") or {}).get("id")))
    if not first_again or not first_again.get("ready") or first_again["cell"] == second["cell"]:
        raise RuntimeError(f"Nearby interiors were not simultaneously ready: {status}")
    return {"belethor": first_again, "arcadia": second}


async def exercise_gate(session):
    await tool(session, "place_go", name="whiterun-gate-inside-looking-out")
    gate = await nearby_door(session, GATE_DOOR)
    def changed_world(state, origin):
        return cell(state).get("interior") is False and (state.get("player") or {}).get("worldspace") != (
            origin.get("player") or {}).get("worldspace")

    outside = await travel(session, gate, changed_world, "Whiterun gate into Tamriel")
    return_gate = await nearby_door(session, GATE_RETURN)
    inside = await travel(session, return_gate, changed_world, "Whiterun gate into the city")
    return {"outside": outside, "inside": inside}


async def walk_through_automatic_door(session, door, target_id, description, vanilla=False):
    if vanilla:
        before, prepared = await tool(session, "no_room_loading"), None
    else:
        before, prepared = await wait_for_prepared(session, door, description)
    # Enter by walking through the proximity trigger with the normal collision controller.
    await asyncio.sleep(0.3)
    origin = await tool(session, "get_state")
    try:
        await tool(session, "walk_to", pos=door["pos"][:2], run=True, stop_distance=40,
                   timeout_seconds=12, wait=False)
        arrival = await wait_for(session, "get_state", lambda state: state.get("inGame") and
                                 cell(state).get("id") == target_id, 25, description)
    finally:
        await tool(session, "walk_stop")
    await asyncio.sleep(2)
    settled = await wait_for(session, "get_state", lambda state: not state.get("faderActive") and
                             not state.get("paused") and "Mist Menu" not in state.get("menus", []),
                             10, f"the Mist Menu and fade to clear after {description}")
    after = await tool(session, "no_room_loading")
    trip = after.get("lastPreparedTrip") or {}
    difference = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    if not vanilla and (difference or trip.get("cell") != target_id or not trip.get("arrived")):
        raise RuntimeError(f"{description} did not use its prepared destination: {after}")
    return {"door": door["id"], "prepared": prepared, "destination": cell(arrival),
            "loadingMenuOpens": difference, "handoff": trip, "walkOrigin": origin["player"]["pos"],
            "settledMenus": settled["menus"]}


async def exercise_automatic_door(session, vanilla=False):
    print("Testing the automatic door at Gromm's Pass", file=sys.stderr)
    await tool(session, "console", command="cow Tamriel 44 -31")
    await wait_for(session, "get_state", lambda state: state.get("inGame") and not state.get("faderActive"),
                   30, "Tamriel near Gromm's Pass")
    await tool(session, "move_to", pos=[180704, -126312, 12500])
    door = await nearby_door(session, AUTO_DOOR)
    target_id = door["teleport"]["cell"]["id"]
    door_x, door_y, door_z = door["pos"]
    dx, dy = 180704 - door_x, -126312 - door_y
    scale = 470 / math.hypot(dx, dy)
    await tool(session, "move_to", pos=[door_x + dx * scale, door_y + dy * scale, door_z + 24])
    return await walk_through_automatic_door(session, door, target_id, "Gromm's Pass cave", vanilla)


async def exercise_graywinter_exit(session):
    print("Testing the automatic exit at Graywinter Watch", file=sys.stderr)
    await position_at_entrance(session, "GraywinterWatch01", [883.5, 922.0, 365.0])
    door = await nearby_door(session, GRAYWINTER_EXIT)
    result = await walk_through_automatic_door(session, door, GRAYWINTER_EXTERIOR, "Graywinter Watch exit")
    grid = (await tool(session, "terrain_grid"))["cells"]
    center = next((row for row in grid if row["cell"] == GRAYWINTER_EXTERIOR), None)
    landing = [row for row in grid if center and abs(row["gridX"] - center["gridX"]) <= 1 and
               abs(row["gridY"] - center["gridY"]) <= 1]
    if len(landing) != 9 or any(not row["attached"] or row["landQuadsInScene"] != 4 for row in landing):
        raise RuntimeError(f"Graywinter Watch terrain was incomplete: {landing}")
    await tool(session, "press_key", key="esc")
    journal = await wait_for(session, "get_state", lambda state: "Journal Menu" in state.get("menus", []),
                             5, "the journal to open after leaving Graywinter Watch")
    result["terrainCells"] = landing
    result["journalMenus"] = journal["menus"]
    await tool(session, "press_key", key="esc")
    return result


async def exercise_trapdoor(session):
    await tool(session, "place_go", name="winterhold-yard-trapdoor")
    trapdoor = await nearby_door(session, "00058244")
    target = (trapdoor["teleport"].get("cell") or {}).get("id")
    down = await travel(session, trapdoor, lambda state, _: cell(state).get("id") == target,
                        "the College trapdoor into the Midden", walk_reach=62)
    ladder = await nearby_door(session, trapdoor["teleport"]["linkedDoor"].upper())
    up = await travel(session, ladder, lambda state, _: cell(state).get("interior") is False,
                      "the Midden ladder up into the College", walk_reach=82)
    return {"down": down, "up": up}


async def position_at_entrance(session, cell_name, position):
    await tool(session, "console", command=f"coc {cell_name}")
    await wait_for(session, "get_state", lambda state: state.get("inGame") and
                   cell(state).get("editorId", "").lower() == cell_name.lower(), 45, cell_name)
    # Use the linked door's native arrival position, which is clear of the door mesh.
    await tool(session, "move_to", pos=position)


async def exercise_cave(session):
    await position_at_entrance(session, "EmbershardMineExterior02", [8849.19, -58119.75, 1446.46])
    entrance = await nearby_door(session, EMBERSHARD_ENTRANCE)
    inside = await travel(session, entrance,
                          lambda state, _: cell(state).get("editorId") == "EmbershardMine01",
                          "the Embershard Mine cave entrance", walk_reach=92)
    exit_door = await nearby_door(session, entrance["teleport"]["linkedDoor"].upper())
    outside = await travel(session, exit_door,
                           lambda state, _: cell(state).get("editorId") == "EmbershardMineExterior02",
                           "the Embershard Mine cave exit", walk_reach=92)
    return {"enter": inside, "exit": outside}


async def exercise_dwemer_lift(session):
    await position_at_entrance(session, "Mzinchaleft01", [-11267.83, -706.98, -2047.23])
    lever = await nearby_door(session, MZINCHALEFT_LIFT)
    down = await travel(session, lever,
                        lambda state, _: cell(state).get("editorId") == "Mzinchaleft02",
                        "the lift down to Mzinchaleft Depths", walk_reach=80)
    return_lever = await nearby_door(session, lever["teleport"]["linkedDoor"].upper())
    up = await travel(session, return_lever,
                      lambda state, _: cell(state).get("editorId") == "Mzinchaleft01",
                      "the lift up from Mzinchaleft Depths", walk_reach=80)
    return {"down": down, "up": up}


async def exercise_great_lift(session):
    print("Testing the Great Lift at Alftand before its quest has powered it", file=sys.stderr)
    await position_at_entrance(session, "BlackreachElevatorAlftand", [22879.92, 12679.19, 2077.87])
    lever = await nearby_door(session, ALFTAND_GREAT_LIFT)
    before, prepared = await wait_for_prepared(session, lever, "the unpowered Great Lift at Alftand")
    interaction = await approach_door(session, lever, 80)
    await tool(session, "press_key", key="e")
    result = await wait_for(session, "get_state", lambda state: state.get("message"), 10, "the lift's power requirement")
    prompt = result["message"]
    after = await tool(session, "no_room_loading")
    if ("needs to be powered on" not in prompt["text"] or cell(result).get("id") != "000237B4" or
            before["loadingMenuOpens"] != after["loadingMenuOpens"] or
            before["lastPreparedTrip"] != after["lastPreparedTrip"]):
        raise RuntimeError(f"The unpowered lift did not keep its normal gate: {prompt}")
    await tool(session, "press_key", key="e")
    return {"prepared": prepared, "interaction": interaction, "prompt": prompt, "travelBlocked": True}


async def select_map_destination(session, name):
    await wait_for(session, "get_state", lambda state: not state.get("paused") and not state.get("faderActive"),
                   15, "free player controls before opening the map")
    await tool(session, "press_key", key="m")
    await wait_for(session, "get_state", lambda state: "MapMenu" in state.get("menus", []), 15, "the world map")
    selected = await tool(session, "select_map_marker", name=name)
    if not selected.get("selected"):
        raise RuntimeError(f"The open map did not list {name}")
    await wait_for(session, "get_state", lambda state: "MessageBoxMenu" in state.get("menus", []),
                   10, f"the native fast travel dialog for {name}")


async def exercise_map_travel(session):
    await tool(session, "place_go", name="whiterun-gate-inside-looking-out")
    await tool(session, "console", command="tmm 1")
    print("Testing cross-world map travel from Whiterun to Riverwood", file=sys.stderr)
    await select_map_destination(session, "Riverwood")
    before = await wait_for(session, "no_room_loading", lambda status: any(
        item.get("mapSelection") and item.get("ready") for item in status.get("preparedDestinations", [])),
        45, "Riverwood to preload while the fast travel confirmation is open")
    answer = await tool(session, "answer_message", text="Riverwood", button="Yes")
    if not answer.get("answered"):
        raise RuntimeError("The Riverwood confirmation no longer matched")
    arrival = await wait_for(session, "get_state", lambda state: state.get("inGame") and
                             (state.get("player") or {}).get("worldspace") == "0000003C" and
                             "MapMenu" not in state.get("menus", []), 45, "arrival at Riverwood")
    after = await tool(session, "no_room_loading")
    trip = after.get("lastPreparedTrip") or {}
    opened = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    if trip.get("kind") != "map" or not trip.get("arrived") or opened:
        raise RuntimeError(f"Riverwood did not use the preloaded map destination: {after}")
    prepared = {"destination": cell(arrival), "loadingMenuOpens": opened, "handoff": trip}

    print("Testing a nearby destination in the active Tamriel grid", file=sys.stderr)
    # Embershard's linked arrival marker is in (2, -14), at the edge of Riverwood's grid.
    # Center the live grid one cell north of the destination so its full neighborhood is loaded.
    await tool(session, "console", command="cow Tamriel 2 -13")
    origin = await wait_for(session, "get_state", lambda state: state.get("inGame") and
                            tuple(math.floor(v / 4096) for v in (state.get("player") or {}).get("pos", [])[:2]) == (2, -13),
                            30, "the cell immediately north of Embershard Mine")
    await select_map_destination(session, "Embershard Mine")
    before = await tool(session, "no_room_loading")
    answer = await tool(session, "answer_message", text="Embershard Mine", button="Yes")
    if not answer.get("answered"):
        raise RuntimeError("The Embershard Mine confirmation no longer matched")
    nearby = await wait_for(session, "get_state", lambda state: state.get("inGame") and
                            (state.get("player") or {}).get("worldspace") == "0000003C" and
                            cell(state).get("id") != cell(origin).get("id") and
                            "MapMenu" not in state.get("menus", []), 45,
                            "arrival outside Embershard Mine")
    after = await tool(session, "no_room_loading")
    local_trip = after.get("lastPreparedTrip") or {}
    opened = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    if (opened or local_trip == trip or local_trip.get("kind") != "map" or not local_trip.get("arrived") or
            local_trip.get("cell") != cell(nearby).get("id")):
        raise RuntimeError(f"The nearby Tamriel trip did not reuse the live grid: {after}")

    print("Testing the native fallback for distant travel within Tamriel", file=sys.stderr)
    await select_map_destination(session, "Ivarstead")
    before = await tool(session, "no_room_loading")
    answer = await tool(session, "answer_message", text="Ivarstead", button="Yes")
    if not answer.get("answered"):
        raise RuntimeError("The Ivarstead confirmation no longer matched")
    arrival = await wait_for(session, "get_state", lambda state: state.get("inGame") and
                             cell(state).get("editorId", "").startswith("Ivarstead"), 45, "arrival at Ivarstead")
    after = await tool(session, "no_room_loading")
    opened = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    if opened < 1 or after.get("lastPreparedTrip") != local_trip:
        raise RuntimeError(f"The distant same-worldspace trip did not use the native route: {after}")
    return {"prepared": prepared,
            "localGrid": {"destination": cell(nearby), "loadingMenuOpens": 0, "handoff": local_trip},
            "distantFallback": {"destination": cell(arrival), "loadingMenuOpens": opened}}


async def exercise_move_to(session):
    print("Testing a native MoveTo to the prepared Palace upstairs cell", file=sys.stderr)
    await enter_palace(session)
    await tool(session, "place_go", name=UPSTAIRS_PLACE)
    door = await nearby_door(session, UPSTAIRS_DOOR)
    before, prepared = await wait_for_prepared(session, door, "Palace upstairs before MoveTo")
    await tool(session, "move_to", ref=door["teleport"]["linkedDoor"])
    arrival = await wait_for(session, "get_state", lambda state: state.get("inGame") and
                             cell(state).get("id") == prepared["cell"], 30, "native MoveTo arrival")
    after = await tool(session, "no_room_loading")
    trip = after.get("lastPreparedTrip") or {}
    difference = after["loadingMenuOpens"] - before["loadingMenuOpens"]
    if difference or trip.get("kind") != "move" or not trip.get("arrived") or trip.get("cell") != prepared["cell"]:
        raise RuntimeError(f"The native MoveTo did not use the prepared destination: {after}")
    return {"destination": cell(arrival), "loadingMenuOpens": difference, "handoff": trip}


async def run(save, launch_timeout, cases, vanilla=False):
    async with stdio_client(connection()) as streams:
        async with ClientSession(*streams) as session:
            await session.initialize()
            if (await tool(session, "game_status"))["running"]:
                raise RuntimeError("Skyrim is already running; this test requires its own session")
            pid = None
            report = {}
            try:
                options = {"background_mode": False, "timeout_seconds": launch_timeout}
                if save:
                    options["save"] = save
                launch = await tool(session, "game_launch", **options)
                if launch.get("error"):
                    raise RuntimeError(launch["error"])
                pid = (await tool(session, "game_status"))["pid"]
                status = await tool(session, "no_room_loading")
                if status.get("active") != (not vanilla) or "preparedDestinations" not in status:
                    raise RuntimeError(f"Unexpected preload status for this test: {status}")
                await tool(session, "console", command='setini "bShowTutorials:Interface" "0"')
                if "palace" in cases:
                    print("Testing the Palace of the Kings interior door", file=sys.stderr)
                    await enter_palace(session)
                    report["palaceInterior"] = await exercise_ready_door(session)
                if "shops" in cases:
                    print("Testing simultaneous shop preloads", file=sys.stderr)
                    report["multipleDestinations"] = await exercise_multiple_destinations(session)
                    report["shopRoundTrip"] = await exercise_shop(session)
                if "gate" in cases:
                    report["cityGate"] = await exercise_gate(session)
                if "trapdoor" in cases:
                    report["trapdoor"] = await exercise_trapdoor(session)
                if "cave" in cases:
                    report["caveEntrance"] = await exercise_cave(session)
                if "dwemer" in cases:
                    report["dwemerLift"] = await exercise_dwemer_lift(session)
                if "great-lift" in cases:
                    report["greatLiftLock"] = await exercise_great_lift(session)
                if "map" in cases:
                    report["mapTravel"] = await exercise_map_travel(session)
                if "move" in cases:
                    report["moveTo"] = await exercise_move_to(session)
                if "automatic" in cases:
                    report["automaticDoor"] = await exercise_automatic_door(session, vanilla)
                if "graywinter" in cases:
                    report["graywinterExit"] = await exercise_graywinter_exit(session)
            finally:
                print(json.dumps(report, indent=2), flush=True)
                if pid and (await tool(session, "game_status"))["pid"] == pid:
                    await tool(session, "game_quit", timeout_seconds=15)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--save", help="existing test save without its .ess suffix")
    parser.add_argument("--launch-timeout", type=float, default=180)
    parser.add_argument("--skip-gate", action="store_true")
    parser.add_argument("--auto-door", action="store_true", help="include the walking fixture at Gromm's Pass")
    parser.add_argument("--trapdoor", action="store_true", help="include the College of Winterhold trapdoor round trip")
    parser.add_argument("--map-travel", action="store_true", help="include fast travel from Whiterun to Riverwood")
    parser.add_argument("--move-to", action="store_true", help="include a native MoveTo to a prepared interior")
    parser.add_argument("--vanilla", action="store_true", help="compare the automatic cave with the plugin disabled")
    parser.add_argument("--only", action="append",
                        choices=["palace", "shops", "gate", "trapdoor", "cave", "dwemer", "great-lift", "map", "move", "automatic", "graywinter"],
                        help="run just these cases; repeat for more than one")
    options = parser.parse_args()
    cases = options.only or [case for case, selected in (
        ("palace", True), ("shops", True), ("gate", not options.skip_gate), ("trapdoor", options.trapdoor),
        ("map", options.map_travel), ("move", options.move_to), ("automatic", options.auto_door),
    ) if selected]
    if options.vanilla and cases != ["automatic"]:
        parser.error("--vanilla requires --only automatic")
    try:
        asyncio.run(run(options.save, options.launch_timeout, cases, options.vanilla))
    except Exception:
        traceback.print_exc()
        sys.exit(1)
