#include <assert.h>             // for assert()
#include <stdlib.h>             // for malloc(), free()
#include <string.h>             // for memcpy(), memset(), strcmp()

// Override the lua_writestringerror() definition in the lauxlib.h below.
#define lua_writestringerror(format, ...) \
    fprintf(stderr, format, __VA_ARGS__)

#include "dacomp.h"
#include "lauxlib.h"            // for luaL_loadfile(), luaL_loadbufferx()
#include "lobject.h"            // for Proto, getproto()
#include "lstate.h"             // for access to lua_State fields
#include "lmem.h"               // for luaM_freearray()



#define toproto(L, i) getproto(L->top + (i))

// Wrap the scripts in nested calls so each passes its results to the next.
// The template is `return (function()end)((function()end)(...))` for two scripts.
// ( chunk... -- combined-chunk )
static status_t combine(lua_State* L)
{
    static const char call[] = "(function()end)(";
    int count = lua_gettop(L);
    assert( count >= 1 );
    if ( count == 1 )
        return LUA_OK;

    size_t size = sizeof("return...") - 1 + (size_t)count * sizeof(call);
    char* source = malloc(size);
    if ( !source )
        return LUA_ERRMEM;
    memcpy(source, "return", sizeof("return") - 1);
    char* out = source + sizeof("return") - 1;
    for ( int i = 0 ; i < count ; i++ ) {
        memcpy(out, call, sizeof(call) - 1);
        out += sizeof(call) - 1;
    }
    memcpy(out, "...", sizeof("...") - 1);
    memset(out + sizeof("...") - 1, ')', count);

    status_t status = luaL_loadbufferx(L, source, size, "?", "t");
    free(source);
    if ( status != LUA_OK )
        return status;
    // ( -- chunk... template-chunk )

    Proto* f = toproto(L, -1);
    assert( count == f->sizep );
    lua_insert(L, 1);
    // ( -- template-chunk chunk... )

    for ( int i = 0 ; i < count ; i++ ) {
        // Replace each "function()end" with the actual chunk on the stack.
        f->p[i] = toproto(L, -1);
        // Redirect first upvalue (_ENV) to reference outer scope instead of local stack.
        if ( f->p[i]->sizeupvalues > 0 )
            f->p[i]->upvalues[0].instack = 0;
        lua_pop(L, 1);
    }
    // The synthetic wrapper has no script line numbers.
    luaM_freearray(L, f->lineinfo, f->sizelineinfo);
    f->lineinfo = NULL;
    f->sizelineinfo = 0;
    // ( -- combined-chunk )
    return LUA_OK;
}

// ( -- combined-chunk ), or an empty stack after reporting an error.
status_t compile_chunk(lua_State* L, char* const filenames[])
{
    status_t status = LUA_OK;
    // Compile each file in order and leave its closure on the stack.
    for ( const char* filename = *filenames ;
          status == LUA_OK && filename != NULL ; filename = *++filenames ) {
        if ( !lua_checkstack(L, LUA_MINSTACK) ) {
            status = LUA_ERRMEM;
            break;
        }
        if ( strcmp(filename, "-") == 0 )
            filename = NULL;
        status = luaL_loadfile(L, filename);
    }
    if ( status == LUA_OK )
        status = combine(L);

    if ( status != LUA_OK ) {
        if ( status == LUA_ERRMEM )
            l_error("not enough memory to compile scripts");
        else if ( status == LUA_ERRSYNTAX ) {
            // The syntax error already includes the chunk name.
            lua_writestringerror("%s\n", lua_tostring(L, -1));
        }
        else
            l_error(lua_tostring(L, -1));
        lua_settop(L, 0);
    }
    return status;
}
