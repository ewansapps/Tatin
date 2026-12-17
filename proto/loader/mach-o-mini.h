/* Sous-ensemble minimal du format Mach-O (format public documenté). */
#pragma once
#include <stdint.h>

#define MH_MAGIC_64   0xfeedfacfu
#define FAT_MAGIC     0xcafebabeu /* stocké en big-endian */
#define FAT_MAGIC_64  0xcafebabfu
#define CPU_TYPE_X86_64 0x01000007
#define MH_EXECUTE    0x2
#define MH_DYLINKER   0x7

#define LC_SEGMENT_64 0x19
#define LC_UNIXTHREAD 0x5
#define LC_MAIN       0x80000028u

struct mach_header_64 {
    uint32_t magic;
    int32_t  cputype, cpusubtype;
    uint32_t filetype, ncmds, sizeofcmds, flags, reserved;
};

struct load_command { uint32_t cmd, cmdsize; };

struct segment_command_64 {
    uint32_t cmd, cmdsize;
    char     segname[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    int32_t  maxprot, initprot;
    uint32_t nsects, flags;
};

struct fat_header { uint32_t magic, nfat_arch; };
struct fat_arch { int32_t cputype, cpusubtype; uint32_t offset, size, align; };

/* LC_UNIXTHREAD pour x86_64 : flavor 4 (x86_THREAD_STATE64), 42 mots. */
struct x86_thread_state64 {
    uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, rflags, cs, fs, gs;
};
