#pragma once
// Metadata-verified IL2CPP access shared by the Azur plugins. Everything here runs inside
// CabbirdIl2CppServiceV1::with_runtime (Game domain) and reports failures by throwing
// azur::ManagedError, which callers catch at the callback boundary.
#include "cabbird/sdk/il2cpp.hpp"

#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>

namespace azur {

using Runtime = cabbird::sdk::il2cpp::Context;
using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Object = CabbirdIl2CppObjectV1;
using Field = CabbirdFieldInfoV1;

// Unity value layouts (engine ABI, not game data).
struct Vec2 { float x{}, y{}; };
struct Vec3 { float x{}, y{}, z{}; };
struct Matrix4 { float columns[16]{}; };
static_assert(sizeof(Vec2) == 8 && sizeof(Vec3) == 12 && sizeof(Matrix4) == 64);

class ManagedError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
[[noreturn]] void Fail(std::string message);
inline void Require(bool condition, std::string_view message) {
    if (!condition) Fail(std::string(message));
}

class Managed final {
public:
    explicit Managed(const Runtime& runtime) : runtime_(runtime), api_(runtime.Functions()) {}
    const Runtime& Context() const noexcept { return runtime_; }
    const CabbirdIl2CppApiV1& Api() const noexcept { return api_; }

    // The class with this full name; fails closed when two images define it.
    Class* FindClass(std::string_view namespaze, std::string_view name) const;
    Class* RequireClass(std::string_view namespaze, std::string_view name) const;
    // Exact shape: storage (static/instance), return type and every parameter type. The nearest
    // declaring class wins and two matching overloads there fail closed.
    const Method* FindMethod(Class* klass, std::string_view name, std::initializer_list<std::string_view> parameters,
                             std::string_view return_type, bool is_static = false) const;
    const Method* RequireMethod(Class* klass, std::string_view name,
                                std::initializer_list<std::string_view> parameters, std::string_view return_type,
                                bool is_static = false) const;
    Field* FindField(Class* klass, std::string_view name, std::string_view type) const;
    Field* RequireField(Class* klass, std::string_view name, std::string_view type) const;
    // A static reference field identified by name and the static flag (Cabbird's p_instance rule).
    Field* RequireStaticReference(Class* klass, std::string_view name) const;

    // Throws with the managed exception message on failure. `instance` is the object for reference
    // types and the unboxed payload for value types (see Unboxed()).
    Object* Call(const Method* method, void* instance = nullptr, std::initializer_list<void*> arguments = {}) const;
    void* Unboxed(Object* boxed) const;

    template <class T>
    T Value(Object* boxed, std::string_view type) const {
        Require(boxed != nullptr, "Managed value was null");
        Require(TypeOf(boxed) == type, "Managed value type mismatch: expected " + std::string(type));
        T value{};
        std::memcpy(&value, Unboxed(boxed), sizeof(T));
        return value;
    }
    template <class T>
    T Call(const Method* method, std::string_view type, void* instance = nullptr,
           std::initializer_list<void*> arguments = {}) const {
        return Value<T>(Call(method, instance, arguments), type);
    }
    template <class T>
    T Read(Object* self, Field* field) const {
        Require(self != nullptr && field != nullptr, "Managed field owner is unavailable");
        T value{};
        api_.il2cpp_field_get_value(self, field, &value);
        return value;
    }

    Object* NewString(std::string_view text) const;
    std::string String(Object* value) const;
    std::string TypeOf(Object* value) const;
    bool DerivesFrom(Object* value, Class* base) const;

private:
    const Runtime& runtime_;
    const CabbirdIl2CppApiV1& api_;
};

}  // namespace azur
