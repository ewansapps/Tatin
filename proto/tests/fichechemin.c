/* Fiche LaunchServices d’applications données par chemin */
#include <stdio.h>
#include <dlfcn.h>
typedef void *id; extern id objc_getClass(const char*); extern id sel_registerName(const char*); extern id objc_msgSend(void);
int main(int c,char**v){
 dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices",1); dlopen("/System/Library/Frameworks/Foundation.framework/Foundation",1);
 for(int i=1;i<c;i++){ id e=0;
  id s=((id(*)(id,id,const char*))objc_msgSend)(objc_getClass("NSString"),sel_registerName("stringWithUTF8String:"),v[i]);
  id u=((id(*)(id,id,id))objc_msgSend)(objc_getClass("NSURL"),sel_registerName("fileURLWithPath:"),s);
  id r=((id(*)(id,id))objc_msgSend)(objc_getClass("LSApplicationRecord"),sel_registerName("alloc"));
  r=((id(*)(id,id,id,_Bool,id*))objc_msgSend)(r,sel_registerName("initWithURL:allowPlaceholder:error:"),u,0,&e);
  id d=((id(*)(id,id))objc_msgSend)(r?r:e,sel_registerName("debugDescription"));
  printf("%s\n",d?((const char*(*)(id,id))objc_msgSend)(d,sel_registerName("UTF8String")):"nil"); fflush(stdout);} }
