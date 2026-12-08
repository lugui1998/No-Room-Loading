#pragma once

namespace Cell::Pristine
{
	// Keep cloned collision objects at their original flags while staged clutter is stilled.
	void FlagsChanged(RE::bhkNiCollisionObject* a_collision, std::uint32_t a_before);
	void FlagsBack(RE::bhkNiCollisionObject* a_collision);
}
