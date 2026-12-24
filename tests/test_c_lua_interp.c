#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include <stdio.h>

/* 内嵌脚本，单二进制即可运行，不依赖外部 .lua 文件 */
static const char *const SCRIPT =
    "greeting = \"Hello from Lua!\"\n"
    "function compute(x, y)\n"
    "    print(string.format(\"[Lua] add(%d, %d) = %d\", x, y, add(x, y)))\n"
    "    return x * x + y * y\n"
    "end\n";

static int c_add(lua_State *L)
{
    int a = (int)luaL_checkinteger(L, 1);
    int b = (int)luaL_checkinteger(L, 2);

    lua_pushinteger(L, a + b);
    return 1;
}

static int report_error(lua_State *L, const char *where)
{
    const char *msg = lua_tostring(L, -1);
    fprintf(stderr, "[Lua error in %s] %s\n", where, msg ? msg : "(unknown error)");
    lua_pop(L, 1);
    return -1;
}

int main(void)
{
    lua_State *L = luaL_newstate();
    luaL_openlibs(L);

    lua_pushcfunction(L, c_add);
    lua_setglobal(L, "add");

    if (luaL_dostring(L, SCRIPT) != LUA_OK)
    {
        report_error(L, "luaL_dostring");
        lua_close(L);
        return -1;
    }

    lua_getglobal(L, "compute");

    if (!lua_isfunction(L, -1))
    {
        fprintf(stderr, "compute is not a lua function\n");
        lua_pop(L, 1);
        lua_close(L);
        return -1;
    }

    lua_pushnumber(L, 10);
    lua_pushnumber(L, 3);

    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        report_error(L, "compute()");
        lua_close(L);
        return -1;
    }

    printf("compute(10, 3) = %.2f\n", lua_tonumber(L, -1));
    lua_pop(L, 1); /* 弹掉 pcall 压入的返回值，恢复栈平衡 */

    lua_getglobal(L, "greeting");
    const char *greeting = lua_tostring(L, -1);
    printf("greeting = %s\n", greeting ? greeting : "(nil)");
    lua_pop(L, 1);

    lua_close(L);

    return 0;
}
