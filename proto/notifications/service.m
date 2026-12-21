/*
 * Service « com.apple.usernotifications.listener » d'openmac : reçoit les notifications des
 * applications macOS (UNUserNotificationCenter) et les confie au bureau Linux, à la place du démon usernoted et du
 * Centre de notifications d'Apple. Programme macOS ; la description des messages vient de UserNotifications.framework
 * (+[UNUserNotificationService serverInterface]).
 * Lancé par tools/notifications.py, avec qui il échange une ligne JSON par message :
 *   sortie : {"op":"montrer","app","id","titre","soustitre","corps","actions":[[id, titre]],"niveau","son"}
 *            {"op":"retirer","app","id"}   {"op":"ouvrir","app"} (mettre l'application au premier plan)
 *   entrée : {"app","id","action"}         action : identifiant d'Apple, « defaut » (clic) ou « fermer »
 */
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "apple.h"

static NSMutableDictionary *apps; /* identifiant de l'application -> App ; tout se passe dans la file principale */

@interface App : NSObject
@property(strong) NSString *ident;
@property(strong) NSMutableSet *observateurs;    /* connexions qui attendent les clics */
@property(strong) NSSet *categories;
@property(strong) NSMutableDictionary *livrees;  /* identifiant -> UNNotification */
@property(strong) NSMutableDictionary *prevues;  /* identifiant -> UNNotificationRequest */
@property(strong) NSMutableArray *reponses;      /* clics reçus avant que l'application n'écoute */
@property(strong) NSNumber *pastille;
@end
@implementation App
@end

/* Boutons décrits dans la fiche de l'application (Info.plist, UNDefaultCategories : Mail, Rappels…) */
static NSSet *categories_fiche(NSString *ident)
{
    NSMutableSet *r = [NSMutableSet set];
    NSArray *urls = LSCopyApplicationURLsForBundleIdentifier(ident, NULL);
    NSBundle *b = urls.count ? [NSBundle bundleWithURL:urls[0]] : nil;
    /* langue du système : ce programme, sans paquet, aurait sinon les textes en anglais */
    NSArray *langues = [NSBundle preferredLocalizationsFromArray:b.localizations forPreferences:[[NSUserDefaults standardUserDefaults] objectForKey:@"AppleLanguages"]];
    NSString *(^texte)(NSString *) = ^(NSString *k) {
        NSString *t = [b localizedStringForKey:k value:@"" table:@"InfoPlist" localizations:langues];
        return t.length && ![t isEqual:k] ? t : [b localizedStringForKey:k value:k table:nil localizations:langues];
    };
    for (NSDictionary *c in b.infoDictionary[@"UNUserNotificationCenter"][@"UNDefaultCategories"]) {
        NSMutableArray *l = [NSMutableArray array];
        for (NSDictionary *x in c[@"UNCategoryActions"]) {
            if (!x[@"UNActionIdentifier"] || !x[@"UNActionTitle"]) continue;
            [l addObject:[UNNotificationAction actionWithIdentifier:x[@"UNActionIdentifier"] title:texte(x[@"UNActionTitle"])
                                                            options:([x[@"UNActionDestructive"] boolValue] ? 2 : 0) | ([x[@"UNActionForeground"] boolValue] ? 4 : 0)]];
        }
        if (c[@"UNCategoryIdentifier"])
            [r addObject:[UNNotificationCategory categoryWithIdentifier:c[@"UNCategoryIdentifier"] actions:l intentIdentifiers:@[] options:0]];
    }
    return r;
}

static App *app_de(NSString *ident)
{
    App *a = apps[ident];
    if (!a) {
        a = [App new];
        a.ident = ident;
        a.observateurs = [NSMutableSet set];
        a.categories = categories_fiche(ident);
        a.livrees = [NSMutableDictionary dictionary];
        a.prevues = [NSMutableDictionary dictionary];
        a.reponses = [NSMutableArray array];
        apps[ident] = a;
    }
    return a;
}

static void dire(NSDictionary *d)
{
    NSMutableData *l = [[NSJSONSerialization dataWithJSONObject:d options:0 error:NULL] mutableCopy];
    if (!l) return;
    [l appendBytes:"\n" length:1];
    const char *p = l.bytes;
    for (size_t n = l.length; n;) {
        ssize_t e = write(1, p, n);
        if (e <= 0) return;
        p += e; n -= e;
    }
}

static UNNotificationCategory *categorie(App *a, UNNotificationRequest *r)
{
    NSString *c = r.content.categoryIdentifier;
    for (UNNotificationCategory *k in a.categories)
        if ([k.identifier isEqual:c]) return k;
    return nil;
}

static void montrer(App *a, UNNotification *n)
{
    UNNotificationContent *c = n.request.content;
    fprintf(stderr, "notification de %s (catégorie %s, %d boutons)\n", a.ident.UTF8String, c.categoryIdentifier.UTF8String ?: "", (int)categorie(a, n.request).actions.count);
    if (!c.title.length && !c.subtitle.length && !c.body.length) return; /* pastille ou son seulement */
    NSMutableArray *actions = [NSMutableArray array];
    for (UNNotificationAction *x in categorie(a, n.request).actions)
        if (x.title.length && ![x isKindOfClass:[UNTextInputNotificationAction class]]) /* pas de saisie de texte */
            [actions addObject:@[ x.identifier, x.title ]];
    dire(@{ @"op": @"montrer", @"app": a.ident, @"id": n.request.identifier, @"titre": c.title ?: @"",
            @"soustitre": c.subtitle ?: @"", @"corps": c.body ?: @"", @"actions": actions,
            @"niveau": @(c.interruptionLevel), @"son": @(c.sound != nil) });
}

/* Application sous les yeux de l'utilisateur (tools/fenetres tient ce fichier) : c'est elle qui décide, comme sur un Mac */
static bool devant(App *a)
{
    char t[256] = "";
    FILE *f = fopen("/opt/openmac/partage/devant", "r");
    if (!f) return false;
    size_t n = fread(t, 1, sizeof t - 1, f);
    fclose(f);
    t[n] = 0;
    return !strcmp(t, a.ident.UTF8String);
}

static void livrer(App *a, UNNotificationRequest *r)
{
    UNNotification *n = [UNNotification notificationWithRequest:r date:[NSDate date]];
    a.livrees[r.identifier] = n;
    NSXPCConnection *c = a.observateurs.anyObject;
    if (!c || !devant(a)) { montrer(a, n); return; }
    id p = [c remoteObjectProxyWithErrorHandler:^(NSError *e) { dispatch_async(dispatch_get_main_queue(), ^{ montrer(a, n); }); }];
    [p willPresentNotification:n forBundleIdentifier:a.ident withCompletionHandler:^(NSUInteger o) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (a.livrees[r.identifier] == n && (o & (1 << 2 | 1 << 4))) montrer(a, n); /* Alert, Banner */
        });
    }];
}

/* Notification prévue pour plus tard (délai, date) : remise à l'heure dite, puis reprogrammée si elle se répète */
static void prevoir(App *a, UNNotificationRequest *r)
{
    NSDate *d = [r.trigger respondsToSelector:@selector(nextTriggerDate)] ? [(id)r.trigger nextTriggerDate] : nil;
    if (!d) { [a.prevues removeObjectForKey:r.identifier]; return; }
    a.prevues[r.identifier] = r;
    /* par étapes d'une minute au plus : un changement d'heure ou une mise en veille ne la décale pas */
    double s = d.timeIntervalSinceNow;
    __block void (^voir)(void);
    void (^v)(void) = ^{
        if (a.prevues[r.identifier] != r) { voir = nil; return; } /* annulée ou remplacée */
        double reste = d.timeIntervalSinceNow;
        if (reste > 0.01) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((reste > 60 ? 60 : reste) * 1e9)), dispatch_get_main_queue(), voir);
            return;
        }
        voir = nil;
        livrer(a, r);
        if (r.trigger.repeats) prevoir(a, r);
        else [a.prevues removeObjectForKey:r.identifier];
    };
    voir = v;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((s > 60 ? 60 : s > 0 ? s : 0) * 1e9)), dispatch_get_main_queue(), v);
}

static void retirer(App *a, NSString *ident)
{
    if (!a.livrees[ident]) return;
    [a.livrees removeObjectForKey:ident];
    dire(@{ @"op": @"retirer", @"app": a.ident, @"id": ident });
}

/* Deux chemins selon l'application : la connexion qu'elle a ouverte, ou le service qu'elle publie pour son délégué */
static void repondre(App *a, NSXPCConnection *c, UNNotificationResponse *r)
{
    if (!c) {
        NSXPCConnection *d = [[NSXPCConnection alloc] initWithMachServiceName:[@"com.apple.usernotifications.delegate." stringByAppendingString:a.ident] options:0];
        d.remoteObjectInterface = [UNUserNotificationCenterDelegateService serverInterface];
        [d resume];
        id p = [d remoteObjectProxyWithErrorHandler:^(NSError *e) {
            dispatch_async(dispatch_get_main_queue(), ^{ [a.reponses addObject:r]; }); /* application fermée : remis quand elle écoutera */
            [d invalidate];
        }];
        [p didReceiveNotificationResponse:r forBundleIdentifier:a.ident withCompletionHandler:^(BOOL ok) { [d invalidate]; }];
        return;
    }
    id p = [c remoteObjectProxyWithErrorHandler:^(NSError *e) { fprintf(stderr, "clic non remis : %s\n", e.description.UTF8String); }];
    [p didReceiveNotificationResponse:r forBundleIdentifier:a.ident withCompletionHandler:^{}];
}

static UNNotificationSettings *reglages(void)
{
    UNMutableNotificationSettings *s = [[UNNotificationSettings emptySettings] mutableCopy];
    s.authorizationStatus = 2; /* autorisé : c'est le bureau Linux qui permet de couper ou de filtrer */
    s.alertSetting = s.badgeSetting = s.soundSetting = s.notificationCenterSetting = 2;
    s.alertStyle = 1; /* bannière */
    return s;
}

/* Objet exposé à chaque application ; les appels arrivent sur la file de la connexion, le travail se fait sur la principale */
@interface Guichet : NSObject
@property(weak) NSXPCConnection *c;
@end
#define SUR(b, ...) do { NSXPCConnection *c = self.c; dispatch_async(dispatch_get_main_queue(), ^{ \
    App *a = app_de(b); __VA_ARGS__ }); } while (0)
@implementation Guichet
- (void)requestAuthorizationWithOptions:(NSUInteger)o forBundleIdentifier:(NSString *)b completionHandler:(void (^)(BOOL, NSError *))f { SUR(b, fprintf(stderr, "autorisation : %s\n", b.UTF8String); f(YES, nil);); }
- (void)requestRemoveAuthorizationForBundleIdentifier:(NSString *)b completionHandler:(void (^)(BOOL, NSError *))f { f(YES, nil); }
- (void)getNotificationSettingsForBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(id))f { f(reglages()); }
- (void)getNotificationSettingsForTopicsWithBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(id))f { f(@{}); }
- (void)getNotificationTopicsForBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(id))f { f([NSSet set]); }
- (void)setNotificationTopics:(NSSet *)t forBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(NSError *))f { f(nil); }
- (void)getNotificationCategoriesForBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(id))f { SUR(b, f(a.categories);); }
- (void)setNotificationCategories:(NSSet *)s forBundleIdentifier:(NSString *)b { SUR(b, if (s.count) a.categories = s;); }
- (void)addNotificationRequest:(UNNotificationRequest *)r forBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(NSError *))f
{
    SUR(b, if (r.trigger) prevoir(a, r); else livrer(a, r); f(nil););
}
- (void)replaceContentForRequestWithIdentifier:(NSString *)i bundleIdentifier:(NSString *)b replacementContent:(UNNotificationContent *)k completionHandler:(void (^)(NSError *))f
{
    SUR(b, if (a.livrees[i]) livrer(a, [UNNotificationRequest requestWithIdentifier:i content:k trigger:nil]); f(nil););
}
- (void)setNotificationRequests:(NSArray *)l forBundleIdentifier:(NSString *)b { [self setNotificationRequests:l forBundleIdentifier:b completionHandler:^(NSError *e) {}]; }
- (void)setNotificationRequests:(NSArray *)l forBundleIdentifier:(NSString *)b completionHandler:(void (^)(NSError *))f
{
    SUR(b, [a.prevues removeAllObjects]; for (UNNotificationRequest *r in l) if (r.trigger) prevoir(a, r); else livrer(a, r); f(nil););
}
- (void)getPendingNotificationRequestsForBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(id))f { SUR(b, f(a.prevues.allValues);); }
- (void)removeAllPendingNotificationRequestsForBundleIdentifier:(NSString *)b completionHandler:(void (^)(BOOL, NSError *))f { SUR(b, [a.prevues removeAllObjects]; f(YES, nil);); }
- (void)removePendingNotificationRequestsWithIdentifiers:(NSArray *)l forBundleIdentifier:(NSString *)b completionHandler:(void (^)(BOOL, NSError *))f { SUR(b, [a.prevues removeObjectsForKeys:l]; f(YES, nil);); }
- (void)removeSimilarNotificationRequests:(NSArray *)l forBundleIdentifier:(NSString *)b completionHandler:(void (^)(BOOL, NSError *))f
{
    SUR(b, for (UNNotificationRequest *r in l) [a.prevues removeObjectForKey:r.identifier]; f(YES, nil););
}
- (void)getDeliveredNotificationsForBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(id))f { SUR(b, f(a.livrees.allValues);); }
- (void)removeAllDeliveredNotificationsForBundleIdentifier:(NSString *)b completionHandler:(void (^)(BOOL, NSError *))f { SUR(b, for (NSString *i in a.livrees.allKeys) retirer(a, i); f(YES, nil);); }
- (void)removeDeliveredNotificationsWithIdentifiers:(NSArray *)l forBundleIdentifier:(NSString *)b completionHandler:(void (^)(BOOL, NSError *))f { SUR(b, for (NSString *i in l) retirer(a, i); f(YES, nil);); }
/* pastilles : l'application dessine déjà la sienne dans le Dock */
- (void)getBadgeNumberForBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(id))f { SUR(b, f(a.pastille ?: @0);); }
- (void)setBadgeNumber:(NSNumber *)n forBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(NSError *))f { SUR(b, a.pastille = n; f(nil);); }
- (void)setBadgeCount:(NSNumber *)n forBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(NSError *))f { SUR(b, a.pastille = n; f(nil);); }
- (void)setBadgeString:(NSString *)n forBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(NSError *))f { f(nil); }
- (void)setObservingUserNotifications:(BOOL)o forBundleIdentifier:(NSString *)b
{
    SUR(b, if (!c) return; fprintf(stderr, "écoute : %s %d\n", b.UTF8String, o);
           if (!o) { [a.observateurs removeObject:c]; return; }
           [a.observateurs addObject:c];
           for (UNNotificationResponse *r in a.reponses) repondre(a, c, r);
           [a.reponses removeAllObjects];);
}
- (void)isAccessToNotificationCenterAllowedForServiceExtensionWithIdentifier:(NSString *)i completionHandler:(void (^)(BOOL, NSError *))f { f(YES, nil); }
- (void)invalidateBundleIdentifier:(NSString *)b {}
- (void)setConnectionDetails:(id)d {}
@end

@interface Accueil : NSObject
@end
@implementation Accueil
- (BOOL)listener:(NSXPCListener *)l shouldAcceptNewConnection:(NSXPCConnection *)c
{
    Guichet *g = [Guichet new];
    g.c = c;
    c.exportedInterface = [UNUserNotificationService serverInterface];
    c.exportedObject = g;
    c.remoteObjectInterface = [UNUserNotificationService clientInterface];
    __weak NSXPCConnection *w = c;
    c.invalidationHandler = ^{
        NSXPCConnection *k = w;
        if (!k) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            for (App *a in apps.allValues) [a.observateurs removeObject:k];
        });
    };
    [c resume];
    return YES;
}
@end

static void recu(NSDictionary *d)
{
    if (![d isKindOfClass:[NSDictionary class]]) return;
    App *a = apps[d[@"app"] ?: @""];
    NSString *i = d[@"id"], *x = d[@"action"];
    UNNotification *n = i ? a.livrees[i] : nil;
    if (!n || !x) return;
    UNNotificationCategory *k = categorie(a, n.request);
    bool ouvrir = false, dire_app = true;
    if ([x isEqual:@"defaut"]) { x = @"com.apple.UNNotificationDefaultActionIdentifier"; ouvrir = true; }
    else if ([x isEqual:@"fermer"]) { x = @"com.apple.UNNotificationDismissActionIdentifier"; dire_app = k.options & 1; /* CustomDismissAction */ }
    else for (UNNotificationAction *y in k.actions) if ([y.identifier isEqual:x]) ouvrir = y.options & 4; /* Foreground */
    [a.livrees removeObjectForKey:i];
    if (ouvrir) dire(@{ @"op": @"ouvrir", @"app": a.ident });
    if (!dire_app) return;
    UNNotificationResponse *r = [UNNotificationResponse responseWithNotification:n actionIdentifier:x];
    NSXPCConnection *c = a.observateurs.anyObject;
    repondre(a, c, r);
}

int main(void)
{
    @autoreleasepool {
        apps = [NSMutableDictionary dictionary];
        static Accueil *accueil;
        accueil = [Accueil new];
        static NSXPCListener *l;
        l = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.usernotifications.listener"];
        l.delegate = accueil;
        [l resume];
        dispatch_async(dispatch_get_global_queue(0, 0), ^{
            static char t[8192];
            while (fgets(t, sizeof t, stdin)) @autoreleasepool {
                NSDictionary *d = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:t length:strlen(t)] options:0 error:NULL];
                dispatch_async(dispatch_get_main_queue(), ^{ recu(d); });
            }
            _exit(0); /* relais Linux arrêté */
        });
    }
    dispatch_main();
}
