#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// The plug-in already holds GPU virtual addresses. Mesa's generated encoder
// takes a relocation callback even when the addresses are final.
#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(address) (*(address))
#define __gen_emit_reloc(context, address) ((void)(context), (void)(address))

// Keep the freestanding build independent of libc's assertion handler.
#pragma push_macro("assert")
#undef assert
#define assert(condition) ((void)sizeof(condition))
#include <v3d_packet_v71_pack.h>
#pragma pop_macro("assert")

#undef __gen_emit_reloc
#undef __gen_address_offset
#undef __gen_address_type
#undef __gen_user_data

#define MALUM_PACKET(stream, packet, ...)                                                                    \
    do {                                                                                                     \
        const struct V3D71_##packet value = {V3D71_##packet##_header, __VA_ARGS__};                          \
        V3D71_##packet##_pack(NULL, (stream)->cur, &value);                                                  \
        (stream)->cur += V3D71_##packet##_length;                                                            \
    } while (0)
