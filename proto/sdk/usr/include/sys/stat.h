#pragma once
#include <time.h>
struct stat { /* agencement à numéros de fichier sur 64 bits */
    dev_t st_dev; mode_t st_mode; nlink_t st_nlink; ino_t st_ino; uid_t st_uid; gid_t st_gid; dev_t st_rdev;
    struct timespec st_atimespec, st_mtimespec, st_ctimespec, st_birthtimespec;
    off_t st_size; blkcnt_t st_blocks; blksize_t st_blksize; unsigned st_flags, st_gen; int st_lspare; long long st_qspare[2];
};
#define st_mtime st_mtimespec.tv_sec
#define S_ISFIFO(m) (((m) & 0170000) == 0010000)
#define S_ISDIR(m) (((m) & 0170000) == 0040000)
#define S_ISREG(m) (((m) & 0170000) == 0100000)
int stat(const char *, struct stat *) __asm("_stat$INODE64"); int fstat(int, struct stat *) __asm("_fstat$INODE64");
int mkdir(const char *, mode_t); int mkfifo(const char *, mode_t); int chmod(const char *, mode_t);
