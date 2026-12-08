#pragma once

namespace Hooks
{
	// The call at a_site must be a relative call to a_callee. Checking only for the call opcode
	// accepted any call at that spot.
	inline bool MatchesCall(std::uintptr_t a_site, REL::RelocationID a_callee)
	{
		const auto* code = reinterpret_cast<const std::uint8_t*>(a_site);
		std::int32_t displacement = 0;
		std::memcpy(&displacement, code + 1, sizeof(displacement));
		return code[0] == 0xE8 && a_site + 5 + displacement == a_callee.address();
	}
}
