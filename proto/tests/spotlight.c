/* Spotlight des applications (corespotlightd) : indexe un texte, puis le retrouve par un mot. Attend « spotlight : ok ».
 * Usage : spotlight [requête] ; corespotlightd est lancé à la demande par la session. */
#include <stdio.h>
#include <dlfcn.h>
typedef void *id; typedef void *SEL;
extern id objc_getClass(const char *); extern SEL sel_registerName(const char *); extern void objc_msgSend(void);
#define M0(r, o, s) ((r (*)(id, SEL))objc_msgSend)(o, sel_registerName(s))
#define M1(r, o, s, t, a) ((r (*)(id, SEL, t))objc_msgSend)(o, sel_registerName(s), a)
#define M2(r, o, s, t, a, u, b) ((r (*)(id, SEL, t, u))objc_msgSend)(o, sel_registerName(s), a, b)
static id C(const char *s) { return M1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, s); }
static const char *D(id o) { return o ? M0(const char *, M0(id, o, "description"), "UTF8String") : "nil"; }
static volatile int indexe, fini, trouves;
int main(int argc, char **argv)
{
    M0(id, objc_getClass("NSAutoreleasePool"), "new");
    if (!dlopen("/System/Library/Frameworks/CoreSpotlight.framework/CoreSpotlight", 2)) { printf("%s\n", dlerror()); return 1; }
    id att = M1(id, M0(id, objc_getClass("CSSearchableItemAttributeSet"), "alloc"), "initWithItemContentType:", id, C("public.text"));
    M1(void, att, "setTitle:", id, C("Recette de la tarte Tatin"));
    M1(void, att, "setContentDescription:", id, C("Des pommes caramélisées au four"));
    id e = ((id (*)(id, SEL, id, id, id))objc_msgSend)(M0(id, objc_getClass("CSSearchableItem"), "alloc"), sel_registerName("initWithUniqueIdentifier:domainIdentifier:attributeSet:"), C("essai-1"), C("essai"), att);
    id index = M0(id, objc_getClass("CSSearchableIndex"), "defaultSearchableIndex");
    printf("disponible : %d\n", M0(signed char, objc_getClass("CSSearchableIndex"), "isIndexingAvailable")); fflush(0);
    M2(void, index, "indexSearchableItems:completionHandler:", id, M1(id, objc_getClass("NSArray"), "arrayWithObject:", id, e), id, (id)^(id err) { printf("indexation : %s\n", D(err)); fflush(0); indexe = 1; });
    id boucle = M0(id, objc_getClass("NSRunLoop"), "currentRunLoop");
#define TOURNE(cond) for (int i = 0; i < 200 && !(cond); i++) M1(void, boucle, "runUntilDate:", id, M1(id, objc_getClass("NSDate"), "dateWithTimeIntervalSinceNow:", double, .1))
    TOURNE(indexe);
    id q = M2(id, M0(id, objc_getClass("CSSearchQuery"), "alloc"), "initWithQueryString:attributes:", id, C(argc > 1 ? argv[1] : "title == \"*tatin*\"cdw"), id, M1(id, objc_getClass("NSArray"), "arrayWithObject:", id, C("title")));
    M1(void, q, "setFoundItemsHandler:", id, (id)^(id items) {
        for (long i = 0; i < M0(long, items, "count"); i++) { id x = M1(id, items, "objectAtIndex:", long, i); printf("trouvé : %s, « %s »\n", D(M0(id, x, "uniqueIdentifier")), D(M0(id, M0(id, x, "attributeSet"), "title"))); trouves++; }
        fflush(0); });
    M1(void, q, "setCompletionHandler:", id, (id)^(id err) { printf("recherche : %s\n", D(err)); fflush(0); fini = 1; });
    M0(void, q, "start");
    TOURNE(fini);
    if (indexe && fini && trouves) printf("spotlight : ok\n");
    fflush(0);
    return 0;
}
