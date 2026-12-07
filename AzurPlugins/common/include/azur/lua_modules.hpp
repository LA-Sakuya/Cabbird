#pragma once
// Kibo Lua modules embedded in the plugins. A module chunk only defines its global API table
// (e.g. __kibo_exp); resources are acquired by later start/tick calls. Loading is idempotent:
// the tables carry a version guard, so re-running a chunk keeps the existing state.
#include "azur/lua_bridge.hpp"

#include <string>
#include <string_view>

namespace azur {

enum class LuaModule { Aura, Exploration, Utilities, Collect, Tasks, EggPoints, Capture, CapturePoints, Pickup, Mill };

// Loads `module` (and its Kibo dependencies) when its API table is missing from the current Lua
// VM, e.g. on first use or after the game restarted Lua. Game domain only.
bool EnsureLuaModule(const Runtime& runtime, const LuaBridge& bridge, LuaModule module, std::string& error);

// Runs a chunk and returns its first value as text ("" for nil). Game domain only.
bool LuaCall(const Runtime& runtime, const LuaBridge& bridge, std::string_view source, std::string& result,
             std::string& error);

}  // namespace azur
