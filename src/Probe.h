#pragma once

// Log helpers: a cell as one line, and which cells the engine keeps loaded and simulated.
namespace Probe
{
#ifdef NO_ROOM_LOADING_DEV
	// The loaded interiors and the cells with high-process actors.
	void DumpWorldState(std::string_view a_reason);
#endif
	std::string DescribeCell(RE::TESObjectCELL* a_cell);
}
