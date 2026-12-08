"""Call the workspace Skyrim MCP server without registering it globally."""

import argparse
import asyncio
import json
import os
import sys
from pathlib import Path

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client


def connection() -> StdioServerParameters:
    server = Path(__file__).with_name("server.py").resolve()
    overrides = {key: os.environ[key] for key in ("SKYRIM_GAME_DIR", "SKYRIM_DOCS_DIR") if key in os.environ}
    return StdioServerParameters(command=sys.executable, args=[str(server)], cwd=str(server.parent), env=overrides)


async def run(tool: str | None, arguments: dict) -> int:
    async with stdio_client(connection()) as (incoming, outgoing):
        async with ClientSession(incoming, outgoing) as session:
            await session.initialize()
            if tool is None:
                result = await session.list_tools()
                print(json.dumps([entry.name for entry in result.tools], indent=2))
                return 0
            result = await session.call_tool(tool, arguments)
            if result.structuredContent is not None:
                print(json.dumps(result.structuredContent, indent=2))
            else:
                print(result.model_dump_json(indent=2))
            return int(bool(result.isError))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", nargs="?", help="tool name, or omit to list available tools")
    parser.add_argument("arguments", nargs="?", default="{}", help="JSON object for tool arguments")
    options = parser.parse_args()
    if options.tool == "game_launch":
        parser.error("launch with a persistent MCP session or the SKSE loader; one-off MCP sessions can terminate the launched game")
    try:
        values = json.loads(options.arguments)
    except json.JSONDecodeError as exc:
        parser.error(f"invalid tool arguments: {exc}")
    if not isinstance(values, dict):
        parser.error("tool arguments must be a JSON object")
    sys.exit(asyncio.run(run(options.tool, values)))
