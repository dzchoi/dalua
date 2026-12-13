// ROM image header fields and API for the 32-bit dropalt ABI.
#ifndef lrom_h
#define lrom_h

#include <stdint.h>
#include "lua.h"

#define LUA_ROM_RIOT_MAGIC UINT32_C(0x544f4952)
#define LUA_ROM_ABI UINT32_C(0x00050304)

// Default dropalt flash layout. Device builds supply these through RIOT.
// Host builds may override them to export for another board layout.
#ifndef SLOT0_OFFSET
#define SLOT0_OFFSET UINT32_C(0x20000)
#endif
#ifndef RIOTBOOT_HDR_LEN
#define RIOTBOOT_HDR_LEN UINT32_C(0x400)
#endif

// A ROM image is the reserved header followed by the native payload.
// These fields extend the existing 16-byte riotboot_hdr_t prefix to 32 bytes.
// The header remains RIOTBOOT_HDR_LEN bytes, with zero padding after the fields.
// The payload has no separate image header.
// chksum retains RIOT coverage over the first three fields and seeds strings.
// All addresses are absolute device addresses. Version the ABI whenever an
// object layout, tag, short-string limit, or hash algorithm changes.
typedef struct luaR_Header {
  uint32_t magic_number;  // Header magic number (always "RIOT").
  uint32_t version;       // Partition version from script modification times.
  uint32_t start_addr;    // Payload size, excluding the header.
  uint32_t chksum;        // RIOT prefix checksum; also the string hash seed.
  uint32_t abi;           // ROM image ABI, independent of REPL binary chunks.
  uint32_t root;          // Root Proto address; also the required payload base.
  uint32_t buckets;       // Address of the ROM short-string hash buckets.
  uint32_t nbuckets;      // Bucket count, a nonzero power of two.
} luaR_Header;

// Device interface: the following two functions are implemented only
// by the device version of lrom.c.
// The caller supplies a readable RIOTBOOT_HDR_LEN-byte header followed by a
// payload with capacity readable bytes.
// Binding checks the ABI, root and bucket bounds, and the RIOT prefix checksum.
// The native object graph is trusted output from the matching host exporter.
// Bind only with no live states; never erase a bound image while a state can
// reference it. The header and pool outlive states. A failed bind leaves the
// previous pointer unchanged.
LUA_API int luaR_bind (const luaR_Header *header, size_t capacity);
// Push a fresh RAM closure for the bound root, with a fresh _ENV upvalue.
// Returns a Lua status, leaving the closure or an error on the stack.
LUA_API int luaR_load (lua_State *L);

// Host interface, implemented only by the host version of lrom.c.
// Dump the Lua closure on top of the stack as a complete ROM image.
// image_base is the header address; the payload starts RIOTBOOT_HDR_LEN bytes
// later. The stack is unchanged. The writer receives bytes valid only during
// its call; return zero on success or a nonzero value to abort. Return LUA_OK,
// the writer's nonzero result, LUA_ERRMEM on allocation/size failure, or
// LUA_ERRRUN for an invalid base, closure, or unsupported constant.
LUA_API int luaR_dump (lua_State *L, uint32_t image_base, uint32_t version,
                       lua_Writer writer, void *data);

// Device core binding; the host implementation does not define it.
#if defined(LUA_CORE)
LUAI_DDEC const luaR_Header *luaR_header;
#endif

#endif
