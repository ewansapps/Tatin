/* Déclarations minimales (Foundation, UserNotifications) pour service.m : seulement ce qu'il utilise. */
#pragma once
#include <objc/objc.h>
#include <stdbool.h>
#include <stdint.h>
typedef unsigned long NSUInteger; typedef long NSInteger;
typedef struct { unsigned long state; id __unsafe_unretained *itemsPtr; unsigned long *mutationsPtr; unsigned long extra[5]; } NSFastEnumerationState;
@class NSString, NSArray, NSDictionary, NSSet, NSDate, NSError, NSData;
__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (instancetype)new; + (instancetype)alloc; - (instancetype)init; + (Class)class;
- (BOOL)isEqual:(id)o; - (BOOL)isKindOfClass:(Class)c; - (BOOL)respondsToSelector:(SEL)s;
- (id)copy; - (id)mutableCopy;
@property(readonly) NSString *description;
@end
@interface NSString : NSObject
@property(readonly) NSUInteger length;
@property(readonly) const char *UTF8String;
- (NSString *)stringByAppendingString:(NSString *)s;
@end
@interface NSConstantString : NSString
@end
@class NSURL, NSDictionary;
@interface NSBundle : NSObject
+ (NSBundle *)bundleWithURL:(NSURL *)u;
@property(readonly) NSDictionary *infoDictionary;
@property(readonly) NSArray *localizations;
+ (NSArray *)preferredLocalizationsFromArray:(NSArray *)l forPreferences:(NSArray *)p;
- (NSString *)localizedStringForKey:(NSString *)k value:(NSString *)v table:(NSString *)t localizations:(NSArray *)l;
@end
@interface NSUserDefaults : NSObject
+ (NSUserDefaults *)standardUserDefaults; - (id)objectForKey:(NSString *)k;
@end
@interface NSNumber : NSObject
+ (NSNumber *)numberWithInt:(int)n; + (NSNumber *)numberWithUnsignedInteger:(NSUInteger)n; + (NSNumber *)numberWithBool:(BOOL)n;
@end
@interface NSNumber (lire)
@property(readonly) BOOL boolValue;
@end
@interface NSDate : NSObject
+ (NSDate *)date;
@property(readonly) double timeIntervalSinceNow;
@end
@interface NSError : NSObject
@end
@interface NSData : NSObject
+ (NSData *)dataWithBytes:(const void *)p length:(NSUInteger)n;
@property(readonly) const void *bytes;
@property(readonly) NSUInteger length;
@end
@interface NSMutableData : NSData
- (void)appendBytes:(const void *)p length:(NSUInteger)n;
@end
@interface NSArray : NSObject
@property(readonly) NSUInteger count;
- (id)objectAtIndexedSubscript:(NSUInteger)i;
+ (instancetype)arrayWithObjects:(const id __unsafe_unretained[])o count:(NSUInteger)n;
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)e objects:(id __unsafe_unretained[])t count:(NSUInteger)n;
@end
@interface NSMutableArray : NSArray
+ (instancetype)array; - (void)addObject:(id)o; - (void)removeAllObjects;
@end
@interface NSSet : NSObject
+ (instancetype)set;
@property(readonly) id anyObject;
@property(readonly) NSUInteger count;
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)e objects:(id __unsafe_unretained[])t count:(NSUInteger)n;
@end
@interface NSMutableSet : NSSet
- (void)addObject:(id)o; - (void)removeObject:(id)o;
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id __unsafe_unretained[])o forKeys:(const id __unsafe_unretained[])k count:(NSUInteger)n;
- (id)objectForKeyedSubscript:(id)k;
@property(readonly) NSArray *allValues, *allKeys;
@end
@interface NSMutableDictionary : NSDictionary
+ (instancetype)dictionary; - (void)setObject:(id)o forKeyedSubscript:(id)k;
- (void)removeObjectForKey:(id)k; - (void)removeObjectsForKeys:(NSArray *)l; - (void)removeAllObjects;
@end
@interface NSJSONSerialization : NSObject
+ (NSData *)dataWithJSONObject:(id)o options:(NSUInteger)p error:(NSError **)e;
+ (id)JSONObjectWithData:(NSData *)d options:(NSUInteger)p error:(NSError **)e;
@end
@interface NSXPCInterface : NSObject
@end
@interface NSXPCConnection : NSObject
@property(strong) NSXPCInterface *exportedInterface, *remoteObjectInterface;
@property(strong) id exportedObject;
@property(copy) void (^invalidationHandler)(void);
- (id)remoteObjectProxyWithErrorHandler:(void (^)(NSError *))f; - (void)resume; - (void)invalidate;
- (instancetype)initWithMachServiceName:(NSString *)n options:(NSUInteger)o;
@end
@interface NSXPCListener : NSObject
- (instancetype)initWithMachServiceName:(NSString *)n; - (void)resume;
@property(weak) id delegate;
@end

@interface UNNotificationTrigger : NSObject
@property(readonly) BOOL repeats;
- (NSDate *)nextTriggerDate;
@end
@interface UNNotificationContent : NSObject
@property(readonly) NSString *title, *subtitle, *body, *categoryIdentifier;
@property(readonly) NSUInteger interruptionLevel;
@property(readonly) id sound;
@end
@interface UNNotificationRequest : NSObject
+ (instancetype)requestWithIdentifier:(NSString *)i content:(UNNotificationContent *)c trigger:(UNNotificationTrigger *)t;
@property(readonly) NSString *identifier;
@property(readonly) UNNotificationContent *content;
@property(readonly) UNNotificationTrigger *trigger;
@end
@interface UNNotification : NSObject
+ (instancetype)notificationWithRequest:(UNNotificationRequest *)r date:(NSDate *)d;
@property(readonly) UNNotificationRequest *request;
@end
@interface UNNotificationAction : NSObject
@property(readonly) NSString *identifier, *title;
@property(readonly) NSUInteger options;
+ (instancetype)actionWithIdentifier:(NSString *)i title:(NSString *)t options:(NSUInteger)o;
@end
@interface UNTextInputNotificationAction : UNNotificationAction
@end
@interface UNNotificationCategory : NSObject
@property(readonly) NSString *identifier;
@property(readonly) NSArray *actions;
@property(readonly) NSUInteger options;
+ (instancetype)categoryWithIdentifier:(NSString *)i actions:(NSArray *)a intentIdentifiers:(NSArray *)n options:(NSUInteger)o;
@end
@interface UNNotificationResponse : NSObject
+ (instancetype)responseWithNotification:(UNNotification *)n actionIdentifier:(NSString *)i;
@end
@interface UNNotificationSettings : NSObject
+ (instancetype)emptySettings;
@end
@interface UNMutableNotificationSettings : UNNotificationSettings
@property NSInteger authorizationStatus, soundSetting, badgeSetting, alertSetting, notificationCenterSetting, alertStyle;
@end
@interface UNUserNotificationService : NSObject
+ (NSXPCInterface *)serverInterface; + (NSXPCInterface *)clientInterface;
@end
@interface UNUserNotificationCenterDelegateService : NSObject
+ (NSXPCInterface *)serverInterface;
@end
@interface NSObject (client)
- (void)willPresentNotification:(UNNotification *)n forBundleIdentifier:(NSString *)b withCompletionHandler:(void (^)(NSUInteger))f;
- (void)didReceiveNotificationResponse:(UNNotificationResponse *)r forBundleIdentifier:(NSString *)b withCompletionHandler:(id)f; /* bloc (void) ou (BOOL) selon le chemin : sa signature est vérifiée à l'arrivée */
@end
NSArray *LSCopyApplicationURLsForBundleIdentifier(NSString *ident, void *erreur) __attribute__((ns_returns_retained)); /* CoreServices */
