// Host exporter: offsets describe the target ABI, never the host C layout.
#include <stddef.h>             // for offsetof(), size_t
#include <stdint.h>             // for fixed-width integer types and limits
#include <stdlib.h>             // for calloc(), realloc(), free()
#include <string.h>             // for memcmp(), memcpy()

#include "lrom.h"
#include "lobject.h"            // for Proto, TString, TValue, and their accessors
#include "lstate.h"             // for access to lua_State fields
#include "lstring.h"            // for luaS_hash()
#include "checksum/fletcher32.h" // for fletcher32()

_Static_assert(sizeof(lua_Integer) == 4 && sizeof(lua_Number) == 4 &&
               sizeof(Instruction) == 4 && sizeof(int) == 4 &&
               sizeof(luaR_Header) == 32 &&
               LUAI_MAXSHORTLEN == 40 && LUA_TPROTO == 9 &&
               LUA_TSHRSTR == 4 && LUA_TLNGSTR == 20 &&
               LUA_TNUMFLT == 3 && LUA_TNUMINT == 19 && BIT_ISCOLLECTABLE == 64,
               "ROM exporter requires the dropalt Lua numeric/tag ABI");

_Static_assert(sizeof(luaR_Header) <= RIOTBOOT_HDR_LEN && RIOTBOOT_HDR_LEN % 4 == 0,
               "Lua metadata must fit in the aligned RIOT header");

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "RIOT checksum requires a little-endian host");

enum {
    ROM_MARKED = 20, // BLACKBIT | ROMBIT
    ROM_PROTO_SIZE = 80,
    ROM_TSTRING_SIZE = 16
};

typedef struct {
    const Proto* p;
    size_t subtree_end;
    uint32_t offset, k, code, children, lines, locals, upvalues;
} RomProto;

typedef struct {
    const TString* s;
    uint32_t offset;
} RomString;

typedef struct {
    RomProto* protos;
    RomString* strings;
    size_t np, ns;
    uint32_t size, payload_base;
    int failed;
    unsigned char* bytes;
} Export;

static uint32_t reserve(Export* e, size_t count, size_t width)
{
    uint64_t start = ((uint64_t)e->size + 3) & ~UINT64_C(3);
    uint64_t size;

    if ( !count )
        return UINT32_MAX;
    if ( count > UINT32_MAX / width ) {
        e->failed = 1;
        return UINT32_MAX;
    }
    size = start + count * width;
    if ( size > UINT32_MAX - e->payload_base ) {
        e->failed = 1;
        return UINT32_MAX;
    }
    e->size = (uint32_t)size;
    return (uint32_t)start;
}

static size_t string_index(const Export* e, const TString* s)
{
    size_t len = tsslen(s);
    for ( size_t i = 0 ; i < e->ns ; i++ ) {
        const TString* entry = e->strings[i].s;
        if ( entry == s
          || (tsslen(entry) == len && memcmp(getstr(entry), getstr(s), len) == 0) )
            return i;
    }
    return e->ns;
}

static void collect_string(Export* e, const TString* s)
{
    RomString* strings;
    if ( !s || e->failed || string_index(e, s) != e->ns )
        return;
    strings = realloc(e->strings, (e->ns + 1) * sizeof(*strings));
    if ( !strings ) {
        e->failed = 1;
        return;
    }
    e->strings = strings;
    e->strings[e->ns++] = (RomString){ .s = s };
}

static void collect_proto(Export* e, const Proto* p)
{
    RomProto* protos;
    if ( e->failed )
        return;
    protos = realloc(e->protos, (e->np + 1) * sizeof(*protos));
    if ( !protos ) {
        e->failed = 1;
        return;
    }
    e->protos = protos;
    size_t index = e->np++;
    e->protos[index] = (RomProto){ .p = p };

    // Pool strings from both constants and debug metadata.
    collect_string(e, p->source);
    for ( int i = 0 ; i < p->sizek ; i++ )
        if ( ttisstring(&p->k[i]) )
            collect_string(e, tsvalue(&p->k[i]));
    for ( int i = 0 ; i < p->sizeupvalues ; i++ )
        collect_string(e, p->upvalues[i].name);
    for ( int i = 0 ; i < p->sizelocvars ; i++ )
        collect_string(e, p->locvars[i].varname);

    // Visit children in preorder and record where this subtree ends.
    for ( int i = 0 ; i < p->sizep ; i++ )
        collect_proto(e, p->p[i]);
    e->protos[index].subtree_end = e->np;
}

static void word(Export* e, uint32_t off, uint32_t value)
{
    memcpy(e->bytes + off, &value, sizeof(value));
}

static void pointer(Export* e, uint32_t off, uint32_t target)
{
    // Offset zero is the root prototype, so absent arrays use a separate sentinel.
    word(e, off, target == UINT32_MAX ? 0 : e->payload_base + target);
}

static void string_pointer(Export* e, uint32_t off, const TString* s)
{
    pointer(e, off, s ? e->strings[string_index(e, s)].offset : UINT32_MAX);
}

int luaR_dump(lua_State* L, uint32_t image_base, uint32_t version,
              lua_Writer writer, void* data)
{
    Export e = {0};
    unsigned char* image = NULL;
    size_t image_size;
    int status = LUA_ERRMEM;
    uint32_t buckets, nbuckets = 1, nshort = 0;

    if ( image_base > UINT32_MAX - RIOTBOOT_HDR_LEN || image_base % 4
      || lua_gettop(L) == 0 || !lua_isfunction(L, -1) || lua_iscfunction(L, -1) )
        return LUA_ERRRUN;
    e.payload_base = image_base + RIOTBOOT_HDR_LEN;

    // Reserve the prototype records first so the root begins at payload offset zero.
    collect_proto(&e, getproto(L->top - 1));
    for ( size_t i = 0 ; i < e.np ; i++ )
        e.protos[i].offset = reserve(&e, 1, ROM_PROTO_SIZE);

    // Lay out each prototype's arrays using the target element widths.
    for ( size_t i = 0 ; i < e.np ; i++ ) {
        RomProto* r = &e.protos[i];
        const Proto* p = r->p;
        r->k = reserve(&e, p->sizek, 8);
        r->code = reserve(&e, p->sizecode, 4);
        r->children = reserve(&e, p->sizep, 4);
        r->lines = reserve(&e, p->sizelineinfo, 4);
        r->locals = reserve(&e, p->sizelocvars, 12);
        r->upvalues = reserve(&e, p->sizeupvalues, 8);
    }

    // Reserve the pooled strings and a power-of-two table for short strings.
    for ( size_t i = 0 ; i < e.ns ; i++ ) {
        const TString* str = e.strings[i].s;
        e.strings[i].offset = reserve(&e, 1, ROM_TSTRING_SIZE + tsslen(str) + 1);
        nshort += str->tt == LUA_TSHRSTR;
    }
    while ( nbuckets < nshort && nbuckets < UINT32_C(0x80000000) )
        nbuckets *= 2;
    buckets = reserve(&e, nbuckets, 4);
    if ( e.failed )
        goto done;

    // Zero-fill padding, unused pointer fields, and string terminators.
    image_size = RIOTBOOT_HDR_LEN + e.size;
    image = calloc(1, image_size);
    if ( !image )
        goto done;

    // The RIOT checksum covers the final payload size and seeds string hashing.
    luaR_Header header = {
        .magic_number = LUA_ROM_RIOT_MAGIC,
        .version = version,
        // ROM images reuse RIOT's firmware entry-address field for payload size.
        .start_addr = e.size,
        .abi = LUA_ROM_ABI,
        .root = e.payload_base,
        .buckets = e.payload_base + buckets,
        .nbuckets = nbuckets
    };
    header.chksum = fletcher32((const uint16_t*)&header,
                              offsetof(luaR_Header, chksum) / sizeof(uint16_t));
    memcpy(image, &header, sizeof(header));

    // Emit the string pool and link short strings into their hash buckets.
    e.bytes = image + RIOTBOOT_HDR_LEN;
    for ( size_t i = 0 ; i < e.ns ; i++ ) {
        RomString* r = &e.strings[i];
        const TString* s = r->s;
        size_t len = tsslen(s);
        uint32_t off = r->offset;
        int shortstr = s->tt == LUA_TSHRSTR;
        uint32_t hash = luaS_hash(getstr(s), len, header.chksum);

        e.bytes[off + 4] = s->tt;
        e.bytes[off + 5] = ROM_MARKED;
        e.bytes[off + 6] = shortstr ? s->extra : 1;  // keyword tag or hash present
        e.bytes[off + 7] = shortstr ? s->shrlen : 0;
        word(&e, off + 8, hash);

        if ( shortstr ) {
            uint32_t slot = buckets + (hash & (nbuckets - 1)) * 4;
            // Reuse the emitted head, which is already an absolute address.
            memcpy(e.bytes + off + 12, e.bytes + slot, sizeof(uint32_t));
            pointer(&e, slot, off);
        }
        else
            word(&e, off + 12, (uint32_t)len);
        memcpy(e.bytes + off + ROM_TSTRING_SIZE, getstr(s), len);
    }

    // Emit each prototype and its arrays with absolute device pointers.
    for ( size_t i = 0 ; i < e.np ; i++ ) {
        RomProto* r = &e.protos[i];
        const Proto* p = r->p;
        uint32_t off = r->offset;

        e.bytes[off + 4] = LUA_TPROTO;
        e.bytes[off + 5] = ROM_MARKED;
        e.bytes[off + 6] = p->numparams;
        e.bytes[off + 7] = p->is_vararg;
        e.bytes[off + 8] = p->maxstacksize;
        word(&e, off + 12, p->sizeupvalues);
        word(&e, off + 16, p->sizek);
        word(&e, off + 20, p->sizecode);
        word(&e, off + 24, p->sizelineinfo);
        word(&e, off + 28, p->sizep);
        word(&e, off + 32, p->sizelocvars);
        word(&e, off + 36, p->linedefined);
        word(&e, off + 40, p->lastlinedefined);

        pointer(&e, off + 44, r->k);
        pointer(&e, off + 48, r->code);
        pointer(&e, off + 52, r->children);
        pointer(&e, off + 56, r->lines);
        pointer(&e, off + 60, r->locals);
        pointer(&e, off + 64, r->upvalues);
        string_pointer(&e, off + 72, p->source);

        // Instructions and line numbers already match the target layout.
        if ( p->sizecode )
            memcpy(e.bytes + r->code, p->code, p->sizecode * sizeof(*p->code));
        // Keep script line numbers available for runtime error messages.
        if ( p->sizelineinfo )
            memcpy(e.bytes + r->lines, p->lineinfo, p->sizelineinfo * sizeof(*p->lineinfo));

        // In preorder the next sibling starts immediately after this subtree.
        size_t child = i + 1;
        for ( int j = 0 ; j < p->sizep ; j++ ) {
            pointer(&e, r->children + j * 4u, e.protos[child].offset);
            child = e.protos[child].subtree_end;
        }

        // Encode upvalue descriptors and local-variable records.
        for ( int j = 0 ; j < p->sizeupvalues ; j++ ) {
            uint32_t at = r->upvalues + j * 8u;
            string_pointer(&e, at, p->upvalues[j].name);
            e.bytes[at + 4] = p->upvalues[j].instack;
            e.bytes[at + 5] = p->upvalues[j].idx;
        }
        for ( int j = 0 ; j < p->sizelocvars ; j++ ) {
            uint32_t at = r->locals + j * 12u;
            string_pointer(&e, at, p->locvars[j].varname);
            word(&e, at + 4, p->locvars[j].startpc);
            word(&e, at + 8, p->locvars[j].endpc);
        }

        // Encode each constant as a 32-bit value followed by its type tag.
        for ( int j = 0 ; j < p->sizek ; j++ ) {
            const TValue* v = &p->k[j];
            uint32_t at = r->k + j * 8u, bits = 0;
            word(&e, at + 4, rttype(v));
            if ( ttisstring(v) )
                string_pointer(&e, at, tsvalue(v));
            else {
                if ( ttisinteger(v) )
                    bits = (uint32_t)ivalue(v);
                else if ( ttisfloat(v) ) {
                    lua_Number n = fltvalue(v);
                    memcpy(&bits, &n, sizeof(bits));
                }
                else if ( ttisboolean(v) )
                    bits = bvalue(v);
                else if ( !ttisnil(v) ) {
                    status = LUA_ERRRUN;
                    goto done;
                }
                word(&e, at, bits);
            }
        }
    }

    status = writer(L, image, image_size, data);

done:
    free(image);
    free(e.protos);
    free(e.strings);
    return status;
}
