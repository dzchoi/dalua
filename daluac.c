#include <ctype.h>              // for isdigit()
#include <errno.h>              // for errno, EINTR
#include <stdint.h>             // for uint32_t, UINT32_MAX
#include <stdlib.h>             // for strtoul()
#include <string.h>             // for strcmp(), strerror()
#include <sys/stat.h>           // for stat()
#include <time.h>               // for time_t, time()
#include <unistd.h>             // for write(), STDOUT_FILENO
#ifdef _WIN32
#include <fcntl.h>              // for _O_BINARY
#include <io.h>                 // for _setmode()
#endif

#include "dacomp.h"             // for compile_chunk(), l_error()
#include "lrom.h"               // for luaR_dump(), SLOT0_OFFSET, RIOTBOOT_HDR_LEN
#include "lauxlib.h"            // for luaL_newstate(), LUA_ERRFILE



// Program name for this application.
const char* const PROGNAME = "daluac";

// The image buffer is valid for the duration of the callback.
static int write_stdout(lua_State* L, const void* bytes, size_t size, void* data)
{
    const char* next = bytes;
    (void)L;
    (void)data;
    while ( size ) {
        ssize_t n = write(STDOUT_FILENO, next, size);
        if ( n < 0 && errno == EINTR )
            continue;
        if ( n <= 0 ) {
            l_error("stdout: %s", n < 0 ? strerror(errno) : "write made no progress");
            return LUA_ERRFILE;
        }
        next += n;
        size -= (size_t)n;
    }
    return LUA_OK;
}

status_t main(int argc, char* argv[])
{
    uint32_t image_base = SLOT0_OFFSET;
    const int override_image_base = argc > 1 && strcmp(argv[1], "--image-base") == 0;
    const int first_file = override_image_base ? 3 : 1;
    time_t latest_mtime = 0;  // January 1, 1970, 00:00:00 UTC
    lua_State* L;
    status_t status;

    if ( argc <= first_file ) {
        fprintf(stderr, "Usage: daluac [--image-base <address>] <script-file>...\n"
                        "       Emits a ROM image for the given image address.\n"
                        "       --image-base defaults to 0x%x (SLOT0_OFFSET).\n",
                        (unsigned)image_base);
        return LUA_ERROPT;
    }

    if ( override_image_base ) {
        char* end;
        unsigned long address;
        errno = 0;
        address = strtoul(argv[2], &end, 0);
        if ( errno || !isdigit((unsigned char)argv[2][0]) || *end
          || address > UINT32_MAX - RIOTBOOT_HDR_LEN || address % 4 ) {
            l_error("invalid image base: %s", argv[2]);
            return LUA_ERROPT;
        }
        image_base = (uint32_t)address;
    }

    // Use script modification times as the RIOT partition version; stdin has no
    // file timestamp, so it contributes the current time.
    for ( int i = first_file ; i < argc ; i++ ) {
        struct stat st;
        time_t mtime;
        if ( !strcmp(argv[i], "-") ) {
            mtime = time(NULL);
        }
        else {
            if ( stat(argv[i], &st) != 0 ) {
                l_error("%s: %s", strerror(errno), argv[i]);
                return LUA_ERRFILE;
            }
            mtime = st.st_mtime;
        }
        if ( mtime > latest_mtime )
            latest_mtime = mtime;
    }

#ifdef _WIN32
    if ( _setmode(STDOUT_FILENO, _O_BINARY) == -1 ) {
        l_error("stdout: %s", strerror(errno));
        return LUA_ERRFILE;
    }
#endif

    L = luaL_newstate();
    if ( !L ) {
        l_error("cannot create Lua environment");
        return LUA_ERRMEM;
    }
    status = compile_chunk(L, argv + first_file);
    if ( status == LUA_OK ) {
        status = luaR_dump(L, image_base, (uint32_t)latest_mtime, write_stdout, NULL);
        if ( status == LUA_ERRMEM )
            l_error("cannot allocate ROM image");
        else if ( status == LUA_ERRRUN )
            l_error("cannot export ROM image");
    }
    lua_close(L);
    return status;
}
