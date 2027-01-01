/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* elf/notes.h */
#ifndef __ELF_NOTES_H_INCLUDED
#define __ELF_NOTES_H_INCLUDED

#ifndef __PLATFORM_H_INCLUDED
#include <sys/platform.h>
#endif

#ifndef __ELFTYPES_H_INCLUDED
#include <elf/elftypes.h>
#endif

__BEGIN_DECLS
#define RTMUX_NOTE_NAME "RTMux"
enum Elf_rtmux_note_types {
    RTMUX_NT_NULL = 0,
    RTMUX_NT_DEBUG_FULLPATH,
    RTMUX_NT_DEBUG_RELOC,
    RTMUX_NT_STACK,
    RTMUX_NT_GENERATOR,
    RTMUX_NT_DEFAULT_LIB,
    RTMUX_NT_CORE_SYSINFO,
    RTMUX_NT_CORE_INFO,
    RTMUX_NT_CORE_STATUS,
    RTMUX_NT_CORE_GREG,
    RTMUX_NT_CORE_FPREG,
    RTMUX_NT_NUM
};

/* RTMUX_NT_STACK: the first stack of a program, in bytes, as one word. The
 * loader raises a smaller request to RTMUX_STACK_MIN, rounds it up to pages and
 * refuses the image with ENOEXEC above RTMUX_STACK_MAX.
 */
#define RTMUX_STACK_MIN (64U * 1024U)
#define RTMUX_STACK_MAX (64U * 1024U * 1024U)

struct rtmux_stack_note {
    Elf32_Word namesz;
    Elf32_Word descsz;
    Elf32_Word type;
    char name[(sizeof RTMUX_NOTE_NAME + 3) & ~(size_t) 3];
    Elf32_Word size;
};

/* State the program's first stack size, once, at file scope of one of its
 * sources. The stack is backed in full and its overflow is fatal: measure the
 * deepest use first. Threads are not affected.
 */
#define RTMUX_STACK_SIZE(bytes)                                     \
    _Static_assert((bytes) >= RTMUX_STACK_MIN &&                    \
                       (bytes) <= RTMUX_STACK_MAX,                  \
                   "stack size outside what the loader takes");     \
    static const struct rtmux_stack_note rtmux_stack_note           \
        __attribute__((section(".note.rtmux.stack"), used,      \
                       aligned(sizeof(Elf32_Word)))) = {        \
            .namesz = sizeof RTMUX_NOTE_NAME,                       \
            .descsz = sizeof(Elf32_Word),                           \
            .type = RTMUX_NT_STACK,                                 \
            .name = RTMUX_NOTE_NAME,                                \
            .size = (bytes),                                        \
    }

typedef struct {
    uint8_t major_version;
    uint8_t minor_version;
    uint16_t flags;
} generator_version;

#define RTMUXELF_GEN_MAJOR 1
#define RTMUXELF_GEN_MINOR 0

/* Generator note flags */
enum { RTMUXELF_FLAG_DYNAMIC = 0x0001, RTMUXELF_FLAG_PRIVATES = 0x0002 };

__END_DECLS
#endif
