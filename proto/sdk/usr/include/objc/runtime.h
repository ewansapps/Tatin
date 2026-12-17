#pragma once
#include <stddef.h>
#include <objc/objc.h>
Class objc_getClass(const char *); Class objc_allocateClassPair(Class, const char *, size_t); void objc_registerClassPair(Class);
BOOL class_addMethod(Class, SEL, IMP, const char *); const char *object_getClassName(id); const char *class_getName(Class); Class object_getClass(id);
