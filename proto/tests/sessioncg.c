/* Session graphique de WindowServer : affiche ses propriétés ; avec « ouvrir », les complète comme le ferait
 * loginwindow (session ouverte, nom de l'utilisateur) : Réglages Système l'exige. */
extern void *dlopen(const char *, int), *dlsym(void *, const char *); extern int printf(const char *, ...);
#define F(t, n) t (*n)() = (t (*)())dlsym((void *)-2, #n)
static char b[4096];
static void montrer(void *d) { F(void *, CFCopyDescription); F(int, CFStringGetCString); if (d) CFStringGetCString(CFCopyDescription(d), b, 4096L, 0x08000100); printf("%s\n", d ? b : "aucune session"); }
int main(int argc, char **argv)
{
    dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", 2); dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", 2);
    F(void *, CGSessionCopyCurrentDictionary); F(int, CGSSessionSetCurrentSessionProperties);
    F(void *, CFDictionaryCreateMutableCopy); F(void *, CFStringCreateWithCString); F(void, CFDictionarySetValue);
    void *d = CGSessionCopyCurrentDictionary();
    if (argc < 2 || !d) { montrer(d); return !d; }
    void *m = CFDictionaryCreateMutableCopy(0L, 0L, d), *vrai = *(void **)dlsym((void *)-2, "kCFBooleanTrue");
#define C(s) CFStringCreateWithCString(0L, s, 0x08000100)
    CFDictionarySetValue(m, C("kCGSessionLoginDoneKey"), vrai);
    CFDictionarySetValue(m, C("kCGSSessionUserNameKey"), C("mac"));
    CFDictionarySetValue(m, C("kCGSessionLongUserNameKey"), C("mac"));
    if (!CGSSessionSetCurrentSessionProperties) { printf("CGSSessionSetCurrentSessionProperties absente\n"); return 1; }
    printf("résultat %d\n", CGSSessionSetCurrentSessionProperties(m));
    montrer(CGSessionCopyCurrentDictionary());
    return 0;
}
