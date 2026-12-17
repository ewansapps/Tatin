#pragma once
#include <sys/types.h>
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
ssize_t read(int, void *, size_t); ssize_t write(int, const void *, size_t); int close(int); int pipe(int[2]); int unlink(const char *);
unsigned sleep(unsigned); int usleep(useconds_t); pid_t getpid(void); uid_t getuid(void), geteuid(void); pid_t fork(void);
off_t lseek(int, off_t, int); int ftruncate(int, off_t); int access(const char *, int); void _exit(int) __attribute__((noreturn));
