"""Compile-check the embedded Lua modules with the game's own xLua (Lua 5.3) runtime.

Usage: python -I tools/check_lua.py <path to xlua.dll> [lua files...]
Copy xlua.dll out of the game folder first (AzurPromiliaJP_Data/Plugins/x86_64/xlua.dll);
the game folder itself must stay untouched. Defaults to common/lua/*.lua. Exit code 1 on errors.
"""
import ctypes
import pathlib
import sys


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    lua = ctypes.CDLL(sys.argv[1])
    lua.luaL_newstate.restype = ctypes.c_void_p
    lua.luaL_loadbufferx.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_char_p]
    lua.lua_tolstring.restype = ctypes.c_char_p
    lua.lua_tolstring.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]
    lua.lua_settop.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lua.lua_close.argtypes = [ctypes.c_void_p]
    root = pathlib.Path(__file__).resolve().parent.parent
    files = [pathlib.Path(p) for p in sys.argv[2:]] or sorted((root / "common" / "lua").glob("*.lua"))
    state = lua.luaL_newstate()
    failed = 0
    for path in files:
        data = path.read_bytes()
        code = lua.luaL_loadbufferx(state, data, len(data), path.name.encode(), None)
        if code:
            failed += 1
            print(f"FAIL {path.name}: {lua.lua_tolstring(state, -1, None).decode('utf-8', 'replace')}")
        else:
            print(f"ok   {path.name}")
        lua.lua_settop(state, 0)
    lua.lua_close(state)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
