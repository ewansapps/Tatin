#pragma once
typedef struct objc_class *Class; typedef struct objc_object { Class isa; } *id; typedef struct objc_selector *SEL; typedef void (*IMP)(void);
typedef signed char BOOL;
#define OBJC_BOOL_IS_CHAR 1
#if __has_feature(objc_bool)
#define YES __objc_yes
#define NO __objc_no
#else
#define YES ((BOOL)1)
#define NO ((BOOL)0)
#endif
#define nil ((id)0)
SEL sel_registerName(const char *);
