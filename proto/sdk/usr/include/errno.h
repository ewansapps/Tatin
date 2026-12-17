#pragma once
extern int *__error(void);
#define errno (*__error())
#define ENOENT 2
#define EINTR 4
#define EEXIST 17
#define EINVAL 22
#define EAGAIN 35
