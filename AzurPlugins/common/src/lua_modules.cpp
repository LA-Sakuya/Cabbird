#include "azur/lua_modules.hpp"

#include "azur/embedded_lua.hpp"

#include <cstdint>
#include <cstdio>
#include <vector>

// A source tree may ship only the modules its plugins use (e.g. only capture*.lua); the missing
// ones are empty here and fail to load with a clear error instead of breaking the build.
namespace azur::lua_sources {
#ifndef AZUR_EMBEDDED_LUA_SOURCES_AURA
inline constexpr std::string_view aura{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_EXPLORATION
inline constexpr std::string_view exploration{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_UTILITIES
inline constexpr std::string_view utilities{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_COLLECT
inline constexpr std::string_view collect{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_TASKS
inline constexpr std::string_view tasks{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_EGG_POINTS
inline constexpr std::string_view egg_points{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_CAPTURE
inline constexpr std::string_view capture{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_CAPTURE_POINTS
inline constexpr std::string_view capture_points{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_MILL
inline constexpr std::string_view mill{};
#endif
#ifndef AZUR_EMBEDDED_LUA_SOURCES_PICKUP
inline constexpr std::string_view pickup{};
#endif
}  // namespace azur::lua_sources

namespace azur {
namespace {

struct ModuleSpec {
    std::string_view global;   // API table the chunk installs
    std::string_view probe;    // function that must exist on it
    std::string_view source;
};

ModuleSpec Spec(LuaModule module) {
    switch (module) {
    case LuaModule::Aura: return {"__kibo_aura", "pass", lua_sources::aura};
    case LuaModule::Exploration: return {"__kibo_exp", "tick", lua_sources::exploration};
    case LuaModule::Utilities: return {"__kibo_util", "radarScan", lua_sources::utilities};
    case LuaModule::Collect: return {"__azur_collect", "next", lua_sources::collect};
    case LuaModule::Tasks: return {"__kibo_task", "findPos", lua_sources::tasks};
    case LuaModule::EggPoints: return {"__azur_egg_points", "count", lua_sources::egg_points};
    case LuaModule::Capture: return {"__azur_capture", "tick", lua_sources::capture};
    case LuaModule::CapturePoints: return {"__azur_capture_points", "live", lua_sources::capture_points};
    case LuaModule::Mill: return {"__azur_mill", "tick", lua_sources::mill};
    case LuaModule::Pickup: return {"__azur_pick", "tick", lua_sources::pickup};
    }
    return {};
}

// FNV-1a of the embedded chunk. Stored next to the API table so a plugin update that changes a
// module reloads it in a Lua VM that still holds the previous definition.
std::string Signature(std::string_view source) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char byte : source) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    char text[17]{};
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::string SignatureGlobal(const ModuleSpec& spec) { return "__azur_sig" + std::string(spec.global); }

bool Loaded(const Runtime& runtime, const LuaBridge& bridge, const ModuleSpec& spec, std::string& error) {
    const std::string probe = "local t = rawget(_G, '" + std::string(spec.global) + "') return (type(t) == 'table' and type(t." +
                              std::string(spec.probe) + ") == 'function' and rawget(_G, '" + SignatureGlobal(spec) +
                              "') == '" + Signature(spec.source) + "') and 'y' or 'n'";
    std::string result;
    if (!LuaCall(runtime, bridge, probe, result, error)) return false;
    return result == "y";
}

bool Load(const Runtime& runtime, const LuaBridge& bridge, LuaModule module, std::string& error) {
    const auto spec = Spec(module);
    error.clear();
    if (spec.source.empty()) {
        error = "Lua module " + std::string(spec.global) + " is not built into this plugin";
        return false;
    }
    if (Loaded(runtime, bridge, spec, error)) return true;
    if (!error.empty()) return false;
    std::vector<std::string> ignored;
    if (!bridge.Evaluate(runtime, spec.source, ignored, error)) {
        // xLua reports some chunk failures (syntax errors) without a message.
        if (error.empty()) error = "Lua module " + std::string(spec.global) + " failed to load";
        return false;
    }
    std::string result;
    const std::string mark = "rawset(_G, '" + SignatureGlobal(spec) + "', '" + Signature(spec.source) + "')";
    if (!LuaCall(runtime, bridge, mark, result, error)) return false;
    if (Loaded(runtime, bridge, spec, error)) return true;
    if (error.empty()) error = "Lua module did not install " + std::string(spec.global);
    return false;
}

}  // namespace

bool LuaCall(const Runtime& runtime, const LuaBridge& bridge, std::string_view source, std::string& result,
             std::string& error) {
    result.clear();
    std::vector<std::string> values;
    if (!bridge.Evaluate(runtime, source, values, error)) return false;
    if (!values.empty() && values.front() != "nil") result = values.front();
    return true;
}

bool EnsureLuaModule(const Runtime& runtime, const LuaBridge& bridge, LuaModule module, std::string& error) {
    // Kibo lua_catalog.json: exploration depends on aura (its combat guard clears guarded targets).
    if (module == LuaModule::Exploration && !Load(runtime, bridge, LuaModule::Aura, error)) return false;
    // Collection offers the generated wild egg candidate positions (tools/gen_egg_points.py).
    if (module == LuaModule::Collect && !Load(runtime, bridge, LuaModule::EggPoints, error)) return false;
    return Load(runtime, bridge, module, error);
}

}  // namespace azur
