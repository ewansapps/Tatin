/* Déclarations (API publiques d'AppKit, Foundation et WebKit) utilisées par le
 * navigateur : le SDK disponible ici est trop ancien pour les contenir. */
#include <objc/objc.h>
#include <stdbool.h>
#include <stdint.h>
typedef long NSInteger; typedef unsigned long NSUInteger; typedef double CGFloat;
typedef struct { CGFloat x, y; } CGPoint; typedef struct { CGFloat width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect; typedef CGRect NSRect; typedef CGSize NSSize;
static inline NSRect NSMakeRect(CGFloat x, CGFloat y, CGFloat w, CGFloat h) { return (NSRect){{x, y}, {w, h}}; }
typedef struct { NSUInteger location, length; } NSRange;
@class NSString, NSArray, NSDictionary, NSURL, NSURLRequest, NSURLResponse, NSError, NSWindow, NSView, NSMenu, NSEvent, WKWebView,
       WKWebViewConfiguration, WKNavigation, WKNavigationAction, WKNavigationResponse, WKDownload, WKFrameInfo, WKWindowFeatures, WKOpenPanelParameters,
       NSToolbar, NSToolbarItem, NSTextField, NSLayoutConstraint, NSLayoutDimension, NSImage, NSColor, NSFont, NSNotification, WKFindResult;

__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (instancetype)alloc; + (instancetype)new; - (instancetype)init; + (Class)class;
- (BOOL)isKindOfClass:(Class)c; - (BOOL)respondsToSelector:(SEL)s;
- (void)addObserver:(id)o forKeyPath:(NSString *)k options:(NSUInteger)f context:(void *)c;
- (void)removeObserver:(id)o forKeyPath:(NSString *)k;
- (void)performSelector:(SEL)s withObject:(id)o afterDelay:(double)d;
@end
@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString *)f, ...; + (instancetype)stringWithUTF8String:(const char *)s;
@property (readonly) NSUInteger length; @property (readonly) const char *UTF8String;
- (BOOL)isEqualToString:(NSString *)s; - (BOOL)hasPrefix:(NSString *)s; - (BOOL)containsString:(NSString *)s;
- (NSString *)stringByAppendingString:(NSString *)s; - (NSString *)stringByAppendingPathComponent:(NSString *)s;
- (NSString *)stringByTrimmingCharactersInSet:(id)c; - (NSString *)stringByAddingPercentEncodingWithAllowedCharacters:(id)c;
- (NSString *)stringByReplacingOccurrencesOfString:(NSString *)a withString:(NSString *)b;
@property (readonly) NSString *stringByDeletingPathExtension, *pathExtension, *lastPathComponent, *lowercaseString;
@end
/* classe des chaînes @"…" du compilateur */
@interface NSConstantString : NSString @end
@interface NSCharacterSet : NSObject + (id)whitespaceAndNewlineCharacterSet; + (id)alphanumericCharacterSet; @end
@interface NSArray<T> : NSObject
+ (instancetype)arrayWithObjects:(const id *)o count:(NSUInteger)n; @property (readonly) NSUInteger count;
- (T)objectAtIndexedSubscript:(NSUInteger)i; @property (readonly) T firstObject;
@end
@interface NSMutableArray<T> : NSArray<T> - (void)addObject:(T)o; - (void)removeObject:(T)o; @end
@interface NSDictionary : NSObject - (id)objectForKey:(id)k; @end
@interface NSLocale : NSObject + (NSArray<NSString *> *)preferredLanguages; @end
@interface NSNumber : NSObject + (id)numberWithBool:(BOOL)b; @end
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)s; + (instancetype)fileURLWithPath:(NSString *)p;
@property (readonly) NSString *absoluteString, *scheme, *host, *path;
@end
@interface NSURLRequest : NSObject + (instancetype)requestWithURL:(NSURL *)u; @property (readonly) NSURL *URL; @end
@interface NSURLResponse : NSObject @property (readonly) NSString *suggestedFilename; @end
@interface NSHTTPURLResponse : NSURLResponse - (NSString *)valueForHTTPHeaderField:(NSString *)n; @end
@interface NSError : NSObject @property (readonly) NSInteger code; @property (readonly) NSString *domain, *localizedDescription; @property (readonly) NSDictionary *userInfo; @end
@interface NSFileManager : NSObject + (instancetype)defaultManager; - (BOOL)fileExistsAtPath:(NSString *)p; @end
@interface NSProcessInfo : NSObject + (instancetype)processInfo; @property (readonly) NSArray<NSString *> *arguments; @end
@interface NSUserDefaults : NSObject + (instancetype)standardUserDefaults; - (NSString *)stringForKey:(NSString *)k; - (void)setObject:(id)o forKey:(NSString *)k; @end
extern NSString *NSHomeDirectory(void);
extern void NSLog(NSString *f, ...);

@interface NSResponder : NSObject - (BOOL)becomeFirstResponder; @end
@interface NSColor : NSObject + (NSColor *)controlAccentColor; + (NSColor *)windowBackgroundColor; + (NSColor *)secondaryLabelColor; @property (readonly) void *CGColor; @end
@interface NSFont : NSObject + (NSFont *)systemFontOfSize:(CGFloat)s; @end
@interface NSImage : NSObject + (NSImage *)imageWithSystemSymbolName:(NSString *)n accessibilityDescription:(NSString *)d; @end
@interface CALayer : NSObject @property void *backgroundColor; @end
@interface NSLayoutConstraint : NSObject @property (getter=isActive) BOOL active; @property float priority; @end
@interface NSLayoutDimension : NSObject
- (NSLayoutConstraint *)constraintGreaterThanOrEqualToConstant:(CGFloat)c; - (NSLayoutConstraint *)constraintEqualToConstant:(CGFloat)c;
@end
@interface NSView : NSResponder
- (instancetype)initWithFrame:(NSRect)r; - (void)addSubview:(NSView *)v; - (void)removeFromSuperview;
@property NSRect frame; @property (readonly) NSRect bounds; @property NSUInteger autoresizingMask; @property (getter=isHidden) BOOL hidden; @property BOOL wantsLayer, translatesAutoresizingMaskIntoConstraints;
@property (readonly) CALayer *layer; @property (readonly) NSWindow *window; @property (copy) NSString *toolTip;
@property (readonly) NSLayoutDimension *widthAnchor, *heightAnchor;
@end
@interface NSControl : NSView @property (weak) id target; @property SEL action; @property (copy) NSString *stringValue; @property (getter=isEnabled) BOOL enabled; @property (strong) NSFont *font; @property NSInteger alignment; @end
@interface NSTextField : NSControl
+ (instancetype)textFieldWithString:(NSString *)s; + (instancetype)labelWithString:(NSString *)s;
@property (copy) NSString *placeholderString; @property (weak) id delegate; @property NSUInteger bezelStyle; @property (strong) NSColor *textColor;
- (void)selectText:(id)s; - (id)currentEditor;
@end
@interface NSButton : NSControl + (instancetype)buttonWithImage:(NSImage *)i target:(id)t action:(SEL)a; + (instancetype)buttonWithTitle:(NSString *)s target:(id)t action:(SEL)a; @property NSUInteger bezelStyle; @end
@interface NSToolbarItem : NSObject - (instancetype)initWithItemIdentifier:(NSString *)i; @property (strong) NSView *view; @property (copy) NSString *label, *toolTip; @property NSInteger visibilityPriority; @property NSSize minSize, maxSize; @end
@interface NSToolbar : NSObject - (instancetype)initWithIdentifier:(NSString *)i; @property (weak) id delegate; @property NSUInteger displayMode; @property BOOL allowsUserCustomization; @end
@class NSEvent;
@interface NSTextField (Souris) - (void)mouseDown:(NSEvent *)e; @end
@interface NSWindowTabGroup : NSObject @property (readonly) NSArray<NSWindow *> *windows; @end
@interface NSWindow : NSResponder
- (instancetype)initWithContentRect:(NSRect)r styleMask:(NSUInteger)m backing:(NSUInteger)b defer:(BOOL)d;
@property (strong) NSView *contentView; @property (copy) NSString *title, *tabbingIdentifier; @property (weak) id delegate; @property (strong) NSToolbar *toolbar;
@property NSInteger titleVisibility, toolbarStyle, tabbingMode; @property (getter=isReleasedWhenClosed) BOOL releasedWhenClosed; @property NSSize minSize;
- (void)makeKeyAndOrderFront:(id)s; - (BOOL)makeFirstResponder:(NSResponder *)r; - (void)center; - (void)performClose:(id)s; - (void)close;
- (void)addTabbedWindow:(NSWindow *)w ordered:(NSInteger)o; - (BOOL)setFrameAutosaveName:(NSString *)n;
@end
@interface NSMenuItem : NSObject @property (strong) NSMenu *submenu; @property NSUInteger keyEquivalentModifierMask; @property (weak) id target; @property (readonly) SEL action; + (NSMenuItem *)separatorItem; @end
@interface NSMenu : NSObject - (instancetype)initWithTitle:(NSString *)t; - (NSMenuItem *)addItemWithTitle:(NSString *)t action:(SEL)a keyEquivalent:(NSString *)k; - (void)addItem:(NSMenuItem *)i; @end
@interface NSApplication : NSResponder
+ (instancetype)sharedApplication; @property (strong) NSMenu *mainMenu, *windowsMenu; @property (weak) id delegate; @property (readonly) NSWindow *keyWindow, *mainWindow;
- (BOOL)setActivationPolicy:(NSInteger)p; - (void)activateIgnoringOtherApps:(BOOL)b; - (void)run;
@end
@interface NSAlert : NSObject @property (copy) NSString *messageText, *informativeText; @property (strong) NSView *accessoryView;
- (NSButton *)addButtonWithTitle:(NSString *)t; - (void)beginSheetModalForWindow:(NSWindow *)w completionHandler:(void (^)(NSInteger r))h; @end
@interface NSOpenPanel : NSObject + (instancetype)openPanel; @property BOOL canChooseFiles, canChooseDirectories, allowsMultipleSelection; @property (readonly) NSArray<NSURL *> *URLs;
- (void)beginSheetModalForWindow:(NSWindow *)w completionHandler:(void (^)(NSInteger r))h; @end
@interface NSWorkspace : NSObject + (instancetype)sharedWorkspace; - (void)activateFileViewerSelectingURLs:(NSArray *)u; @end
@interface NSAppleEventManager : NSObject @end

@interface WKPreferences : NSObject @property BOOL javaScriptCanOpenWindowsAutomatically; @property (getter=isElementFullscreenEnabled) BOOL elementFullscreenEnabled; @end
@interface WKWebViewConfiguration : NSObject @property (copy) NSString *applicationNameForUserAgent; @property (strong) WKPreferences *preferences; @end
@interface WKFrameInfo : NSObject @property (readonly, getter=isMainFrame) BOOL mainFrame; @property (readonly, copy) NSURLRequest *request; @end
@interface WKNavigationAction : NSObject @property (readonly, copy) WKFrameInfo *targetFrame; @property (readonly, copy) NSURLRequest *request; @property (readonly) BOOL shouldPerformDownload; @property (readonly) NSUInteger modifierFlags; @property (readonly) NSInteger navigationType, buttonNumber; @end
@interface WKNavigationResponse : NSObject @property (readonly, copy) NSURLResponse *response; @property (readonly) BOOL canShowMIMEType; @end
@interface WKOpenPanelParameters : NSObject @property (readonly) BOOL allowsMultipleSelection, allowsDirectories; @end
@interface WKDownload : NSObject @property (weak) id delegate; @end
@interface WKFindConfiguration : NSObject @property BOOL backwards, wraps; @end
@interface WKFindResult : NSObject @property (readonly) BOOL matchFound; @end
@interface WKWebView : NSView
- (instancetype)initWithFrame:(NSRect)r configuration:(WKWebViewConfiguration *)c;
@property (weak) id navigationDelegate, UIDelegate; @property (readonly) NSURL *URL; @property (readonly) NSString *title; @property (readonly) double estimatedProgress;
@property (readonly, getter=isLoading) BOOL loading; @property (readonly) BOOL canGoBack, canGoForward; @property BOOL allowsBackForwardNavigationGestures, allowsMagnification; @property CGFloat pageZoom; @property (getter=isInspectable) BOOL inspectable;
- (WKNavigation *)loadRequest:(NSURLRequest *)r; - (WKNavigation *)loadHTMLString:(NSString *)h baseURL:(NSURL *)u; - (WKNavigation *)loadFileURL:(NSURL *)f allowingReadAccessToURL:(NSURL *)r;
- (WKNavigation *)goBack; - (WKNavigation *)goForward; - (WKNavigation *)reload; - (void)stopLoading;
- (void)findString:(NSString *)s withConfiguration:(WKFindConfiguration *)c completionHandler:(void (^)(WKFindResult *r))h;
@end
@interface WKWebView (Telechargement) - (void)startDownloadUsingRequest:(NSURLRequest *)r completionHandler:(void (^)(WKDownload *))h; @end
