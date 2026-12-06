#include "azur/managed.hpp"

#include "azur/lua_bridge.hpp"

#include <cstdint>

namespace azur {
namespace {
constexpr std::uint32_t kStatic = 0x10u;
}

void Fail(std::string message) { throw ManagedError(std::move(message)); }

// Kibo 0x180004410 order: Assembly-CSharp first, then every other image. A tool or hot-update
// assembly may carry a second class with the same full name; ambiguity inside a tier fails closed.
Class* Managed::FindClass(std::string_view namespaze, std::string_view name) const {
    const std::string ns(namespaze), short_name(name);
    std::size_t count{};
    auto* domain = api_.il2cpp_domain_get();
    if (!domain) return nullptr;
    const auto** assemblies = api_.il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies || count > 4096) return nullptr;
    const auto gameplay = [&](CabbirdIl2CppImageV1* image) {
        const char* raw = api_.il2cpp_image_get_name(image);
        const std::string_view image_name = raw ? raw : "";
        return image_name == "Assembly-CSharp" || image_name == "Assembly-CSharp.dll";
    };
    for (int tier = 0; tier < 2; ++tier) {
        Class* match{};
        for (std::size_t i = 0; i < count; ++i) {
            auto* image = assemblies[i] ? api_.il2cpp_assembly_get_image(assemblies[i]) : nullptr;
            if (!image || gameplay(image) != (tier == 0)) continue;
            auto* klass = api_.il2cpp_class_from_name(image, ns.c_str(), short_name.c_str());
            if (!klass || klass == match) continue;
            if (match) return nullptr;
            match = klass;
        }
        if (match) return match;
    }
    return nullptr;
}

Class* Managed::RequireClass(std::string_view namespaze, std::string_view name) const {
    auto* klass = FindClass(namespaze, name);
    if (!klass) Fail("Missing or ambiguous class " + std::string(namespaze) + "." + std::string(name));
    return klass;
}

const Method* Managed::FindMethod(Class* klass, std::string_view name,
                                  std::initializer_list<std::string_view> parameters, std::string_view return_type,
                                  bool is_static) const {
    for (auto* current = klass; current; current = api_.il2cpp_class_get_parent(current)) {
        const Method* match{};
        bool ambiguous{};
        void* iterator{};
        while (const auto* method = api_.il2cpp_class_get_methods(current, &iterator)) {
            const char* candidate = api_.il2cpp_method_get_name(method);
            if (!candidate || name != candidate || api_.il2cpp_method_get_param_count(method) != parameters.size())
                continue;
            std::uint32_t implementation{};
            if (((api_.il2cpp_method_get_flags(method, &implementation) & kStatic) != 0) != is_static) continue;
            if (runtime_.TypeName(api_.il2cpp_method_get_return_type(method)) != return_type) continue;
            std::uint32_t index{};
            bool matches = true;
            for (const auto expected : parameters) {
                if (runtime_.TypeName(api_.il2cpp_method_get_param(method, index++)) != expected) {
                    matches = false;
                    break;
                }
            }
            if (!matches) continue;
            if (match) ambiguous = true;
            match = method;
        }
        if (match) return ambiguous ? nullptr : match;
    }
    return nullptr;
}

const Method* Managed::RequireMethod(Class* klass, std::string_view name,
                                     std::initializer_list<std::string_view> parameters,
                                     std::string_view return_type, bool is_static) const {
    Require(klass != nullptr, "Method owner class is unavailable: " + std::string(name));
    const auto* method = FindMethod(klass, name, parameters, return_type, is_static);
    if (!method) Fail("Missing method signature " + std::string(name));
    return method;
}

Field* Managed::FindField(Class* klass, std::string_view name, std::string_view type) const {
    const std::string owned(name);
    auto* field = klass ? runtime_.FindField(klass, owned.c_str()) : nullptr;
    if (!field || runtime_.TypeName(api_.il2cpp_field_get_type(field)) != type) return nullptr;
    return field;
}

Field* Managed::RequireField(Class* klass, std::string_view name, std::string_view type) const {
    auto* field = FindField(klass, name, type);
    if (!field) Fail("Missing field " + std::string(name) + " : " + std::string(type));
    return field;
}

Field* Managed::RequireStaticReference(Class* klass, std::string_view name) const {
    const std::string owned(name);
    auto* field = klass ? runtime_.FindField(klass, owned.c_str()) : nullptr;
    if (!field || (api_.il2cpp_field_get_flags(field) & kStatic) == 0)
        Fail("Missing static field " + std::string(name));
    return field;
}

Object* Managed::Call(const Method* method, void* instance, std::initializer_list<void*> arguments) const {
    Require(method != nullptr, "Managed method is unavailable");
    Object* result{};
    Object* exception{};
    void** argv = arguments.size() ? const_cast<void**>(arguments.begin()) : nullptr;
    if (!runtime_.Invoke(method, static_cast<Object*>(instance), argv, &result, &exception))
        Fail(exception ? ExceptionMessage(runtime_, exception) : "Managed call faulted");
    return result;
}

void* Managed::Unboxed(Object* boxed) const {
    Require(boxed != nullptr, "Managed value was null");
    auto* raw = api_.il2cpp_object_unbox(boxed);
    Require(raw != nullptr, "Managed value could not be unboxed");
    return raw;
}

Object* Managed::NewString(std::string_view text) const {
    Require(text.find('\0') == std::string_view::npos, "Managed string contains NUL");
    const std::string owned(text);
    auto* value = api_.il2cpp_string_new(owned.c_str());
    Require(value != nullptr, "Managed string allocation failed");
    return value;
}

std::string Managed::String(Object* value) const {
    if (!value) return {};
    return runtime_.ReadString(value, 1u << 16).value_or(std::string{});
}

std::string Managed::TypeOf(Object* value) const {
    if (!value) return {};
    auto* klass = api_.il2cpp_object_get_class(value);
    return klass ? runtime_.TypeName(api_.il2cpp_class_get_type(klass)) : std::string{};
}

bool Managed::DerivesFrom(Object* value, Class* base) const {
    if (!value || !base) return false;
    auto* klass = api_.il2cpp_object_get_class(value);
    for (unsigned depth = 0; klass && depth < 256; ++depth, klass = api_.il2cpp_class_get_parent(klass))
        if (klass == base) return true;
    return false;
}

}  // namespace azur
