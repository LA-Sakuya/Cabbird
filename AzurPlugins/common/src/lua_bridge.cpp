#include "azur/lua_bridge.hpp"

#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace azur {
namespace {

using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Object = CabbirdIl2CppObjectV1;

constexpr std::uint32_t kMethodStatic = 0x10u;
constexpr std::size_t kMaximumStringUnits = 1u << 20;

bool ImageNameMatches(const char* actual, std::string_view expected) {
    if (!actual) return false;
    const std::string_view name(actual);
    return name == expected || (name.size() == expected.size() + 4 && name.starts_with(expected) &&
                                name.ends_with(".dll"));
}

// Both captured CN/Global images put LuaManager in Assembly-CSharp. Never bind a same-named
// class from another image.
Class* FindClassInImage(const Runtime& runtime, std::string_view image_name, const char* namespaze,
                        const char* name) {
    const auto& api = runtime.Functions();
    std::size_t count{};
    auto* domain = api.il2cpp_domain_get();
    if (!domain) return nullptr;
    const auto** assemblies = api.il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies || count > 4096) return nullptr;
    for (std::size_t i = 0; i < count; ++i) {
        auto* image = api.il2cpp_assembly_get_image(assemblies[i]);
        if (image && ImageNameMatches(api.il2cpp_image_get_name(image), image_name))
            return api.il2cpp_class_from_name(image, namespaze, name);
    }
    return nullptr;
}

// Exact shape match: static storage, return type and every parameter type.
const Method* FindStaticMethod(const Runtime& runtime, Class* klass, const char* name,
                               std::initializer_list<const char*> parameters, std::string_view return_type) {
    const auto& api = runtime.Functions();
    void* iterator{};
    while (const auto* method = api.il2cpp_class_get_methods(klass, &iterator)) {
        const char* candidate = api.il2cpp_method_get_name(method);
        if (!candidate || std::strcmp(candidate, name) != 0 ||
            api.il2cpp_method_get_param_count(method) != parameters.size())
            continue;
        std::uint32_t implementation{};
        if ((api.il2cpp_method_get_flags(method, &implementation) & kMethodStatic) == 0) continue;
        if (runtime.TypeName(api.il2cpp_method_get_return_type(method)) != return_type) continue;
        std::uint32_t index{};
        bool matches = true;
        for (const auto* expected : parameters) {
            if (runtime.TypeName(api.il2cpp_method_get_param(method, index++)) != expected) {
                matches = false;
                break;
            }
        }
        if (matches) return method;
    }
    return nullptr;
}

std::string ObjectTypeName(const Runtime& runtime, Object* object) {
    const auto& api = runtime.Functions();
    auto* klass = api.il2cpp_object_get_class(object);
    return klass ? runtime.TypeName(api.il2cpp_class_get_type(klass)) : std::string{};
}

std::string RenderValue(const Runtime& runtime, Object* value) {
    if (!value) return "nil";
    const auto& api = runtime.Functions();
    const auto type = ObjectTypeName(runtime, value);
    if (type == "System.String") {
        if (auto text = runtime.ReadString(value, kMaximumStringUnits)) return *text;
        return "<unreadable string>";
    }
    const void* raw = (type == "System.Boolean" || type == "System.Int64" || type == "System.Int32" ||
                       type == "System.Double" || type == "System.Single")
                          ? api.il2cpp_object_unbox(value)
                          : nullptr;
    if (raw) {
        if (type == "System.Boolean") return *static_cast<const bool*>(raw) ? "true" : "false";
        if (type == "System.Int64") return std::to_string(*static_cast<const std::int64_t*>(raw));
        if (type == "System.Int32") return std::to_string(*static_cast<const std::int32_t*>(raw));
        if (type == "System.Double") return std::to_string(*static_cast<const double*>(raw));
        return std::to_string(*static_cast<const float*>(raw));
    }
    return "<" + (type.empty() ? std::string("object") : type) + ">";
}

}  // namespace

std::string ExceptionMessage(const Runtime& runtime, Object* exception) {
    if (!exception) return {};
    const auto& api = runtime.Functions();
    std::string result = ObjectTypeName(runtime, exception);
    auto* klass = api.il2cpp_object_get_class(exception);
    if (const auto* get_message = klass ? runtime.FindMethod(klass, "get_Message", 0) : nullptr) {
        Object* message{};
        if (runtime.Invoke(get_message, exception, nullptr, &message) && message)
            if (auto text = runtime.ReadString(message, kMaximumStringUnits)) result += ": " + *text;
    }
    return result;
}

bool LuaBridge::Bind(const Runtime& runtime, std::string& error) {
    error.clear();
    if (Bound()) return true;
    auto* klass = FindClassInImage(runtime, "Assembly-CSharp", "Lens.Framework.Managers", "LuaManager");
    if (!klass) {
        error = "Assembly-CSharp:Lens.Framework.Managers.LuaManager is not loaded";
        return false;
    }
    const auto* started = FindStaticMethod(runtime, klass, "IsLuaStarted", {}, "System.Boolean");
    const auto* evaluate = FindStaticMethod(runtime, klass, "DoString", {"System.String"}, "System.Object[]");
    if (!started || !evaluate) {
        error = "LuaManager method shapes do not match IsLuaStarted()/DoString(string)";
        return false;
    }
    is_started_ = started;
    do_string_ = evaluate;
    return true;
}

bool LuaBridge::Started(const Runtime& runtime, std::string& error) const {
    error.clear();
    if (!is_started_) { error = "Lua bridge is not bound"; return false; }
    Object* boxed{};
    Object* exception{};
    if (!runtime.Invoke(is_started_, nullptr, nullptr, &boxed, &exception)) {
        error = exception ? ExceptionMessage(runtime, exception) : "IsLuaStarted faulted";
        return false;
    }
    const void* raw = boxed && ObjectTypeName(runtime, boxed) == "System.Boolean"
                          ? runtime.Functions().il2cpp_object_unbox(boxed)
                          : nullptr;
    if (!raw) { error = "IsLuaStarted did not return a Boolean"; return false; }
    return *static_cast<const bool*>(raw);
}

bool LuaBridge::Evaluate(const Runtime& runtime, std::string_view source, std::vector<std::string>& values,
                         std::string& error) const {
    values.clear();
    error.clear();
    if (!do_string_) { error = "Lua bridge is not bound"; return false; }
    if (source.find('\0') != std::string_view::npos) { error = "Lua source contains a NUL character"; return false; }
    const auto& api = runtime.Functions();
    const std::string owned(source);
    auto* script = api.il2cpp_string_new(owned.c_str());
    if (!script) { error = "Managed string allocation failed"; return false; }
    void* arguments[]{script};
    Object* response{};
    Object* exception{};
    if (!runtime.Invoke(do_string_, nullptr, arguments, &response, &exception)) {
        error = exception ? ExceptionMessage(runtime, exception) : "DoString faulted";
        return false;
    }
    if (!response) return true;
    if (ObjectTypeName(runtime, response) != "System.Object[]") {
        error = "DoString did not return Object[]";
        return false;
    }
    const auto count = api.il2cpp_array_length(response);
    for (std::uint32_t i = 0; i < count; ++i) {
        Object* element{};
        if (!runtime.ArrayReferenceAt(response, i, &element)) {
            error = "DoString result element could not be read";
            return false;
        }
        values.push_back(RenderValue(runtime, element));
    }
    return true;
}

}  // namespace azur
