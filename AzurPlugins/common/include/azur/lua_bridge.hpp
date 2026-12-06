#pragma once
// Calls the game's own Lua VM through Lens.Framework.Managers.LuaManager (ported from Kibo).
// Every member must be called inside CabbirdIl2CppServiceV1::with_runtime, i.e. on Game.
#include "cabbird/sdk/il2cpp.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace azur {

using Runtime = cabbird::sdk::il2cpp::Context;

class LuaBridge final {
public:
    // Resolves LuaManager.IsLuaStarted() and LuaManager.DoString(string). Cheap once bound.
    bool Bind(const Runtime& runtime, std::string& error);
    bool Started(const Runtime& runtime, std::string& error) const;
    // Runs a chunk and renders every returned value as text (nil, strings, numbers, booleans,
    // otherwise the managed type name). A Lua error surfaces as the managed exception message.
    bool Evaluate(const Runtime& runtime, std::string_view source,
                  std::vector<std::string>& values, std::string& error) const;
    bool Bound() const noexcept { return do_string_ != nullptr; }
    void Reset() noexcept { is_started_ = nullptr; do_string_ = nullptr; }

private:
    const CabbirdMethodInfoV1* is_started_{};
    const CabbirdMethodInfoV1* do_string_{};
};

// Managed exception text for diagnostics; empty when no message can be read.
std::string ExceptionMessage(const Runtime& runtime, CabbirdIl2CppObjectV1* exception);

}  // namespace azur
