#pragma once

namespace Preload
{
	void Install();
	void Clear();
	void ClearWorld();
#ifdef NO_ROOM_LOADING_DEV
	json Status();
#endif
}
