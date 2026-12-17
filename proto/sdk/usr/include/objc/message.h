#pragma once
#include <objc/objc.h>
/* sans prototype : chaque appel convertit vers le bon type */
void objc_msgSend(void); void objc_msgSend_stret(void);
