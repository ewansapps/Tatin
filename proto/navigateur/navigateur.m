/*
 * Navigateur : petit navigateur Web pour openmac, autour du WebKit d'Apple
 * (WKWebView, API publique). Une fenêtre par page, réunies en onglets par AppKit.
 */
#import "apple.h"

#define ACCUEIL @"https://duckduckgo.com/"
#define RECHERCHE @"https://duckduckgo.com/?q="
enum { CMD = 1 << 20, MAJ = 1 << 17, ALT = 1 << 19, CTRL = 1 << 18 };

@class Page;
static NSMutableArray<Page *> *pages;

/* texte français si macOS est en français, anglais sinon */
static NSString *T(NSString *fr, NSString *en)
{
    static int l = -1;
    if (l < 0) l = [[NSLocale preferredLanguages].firstObject hasPrefix:@"fr"];
    return l ? fr : en;
}

static NSString *echappe(NSString *s)
{
    s = [s stringByReplacingOccurrencesOfString:@"&" withString:@"&amp;"];
    s = [s stringByReplacingOccurrencesOfString:@"<" withString:@"&lt;"];
    return [s stringByReplacingOccurrencesOfString:@"\"" withString:@"&quot;"];
}

/* Adresse tapée : URL complète, nom de site, ou recherche. */
static NSURL *adresse(NSString *t)
{
    t = [t stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (!t.length) return nil;
    BOOL espace = [t containsString:@" "];
    if (!espace && ([t containsString:@"://"] || [t hasPrefix:@"about:"])) return [NSURL URLWithString:t];
    if ([t hasPrefix:@"/"]) return [NSURL fileURLWithPath:t];
    if (!espace && ([t hasPrefix:@"localhost"] || [t hasPrefix:@"127."] || [t hasPrefix:@"192.168."] || [t hasPrefix:@"["]))
        return [NSURL URLWithString:[@"http://" stringByAppendingString:t]];
    if (!espace && [t containsString:@"."] && ![t hasPrefix:@"."]) {
        NSURL *u = [NSURL URLWithString:[@"https://" stringByAppendingString:t]];
        if (u.host.length) return u;
    }
    return [NSURL URLWithString:[RECHERCHE stringByAppendingString:[t stringByAddingPercentEncodingWithAllowedCharacters:[NSCharacterSet alphanumericCharacterSet]]]];
}

/* Champ d'adresse : le premier clic sélectionne toute l'adresse. */
@interface Champ : NSTextField @property BOOL vient; @end
@implementation Champ
- (BOOL)becomeFirstResponder { self.vient = YES; return [super becomeFirstResponder]; }
- (void)mouseDown:(NSEvent *)e
{
    BOOL vient = self.vient; /* AppKit active le champ avant de transmettre le clic */
    self.vient = NO;
    [super mouseDown:e];
    if (vient) [self performSelector:@selector(selectText:) withObject:nil afterDelay:0];
}
@end

@interface Page : NSObject
@property (strong) NSWindow *fenetre;
@property (strong) WKWebView *web;
@property (strong) NSTextField *champ, *cherche, *etat;
@property (strong) NSButton *recule, *avance, *recharge;
@property (strong) NSView *barre, *bandeau;
@property (strong) NSURL *telecharge;
- (instancetype)initAvec:(WKWebViewConfiguration *)conf dans:(NSWindow *)groupe;
- (void)ouvre:(NSURL *)u;
@end

static Page *page_active(void)
{
    NSApplication *app = [NSApplication sharedApplication];
    for (int tour = 0; tour < 2; tour++) {
        NSWindow *w = tour ? app.mainWindow : app.keyWindow;
        for (NSUInteger i = 0; i < pages.count; i++) if (pages[i].fenetre == w) return pages[i];
    }
    return nil;
}

@implementation Page
- (NSButton *)bouton:(NSString *)symbole aide:(NSString *)aide action:(SEL)a
{
    NSButton *b = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:symbole accessibilityDescription:aide] target:self action:a];
    b.bezelStyle = 11; /* barre d'outils */
    b.toolTip = aide;
    return b;
}

- (instancetype)initAvec:(WKWebViewConfiguration *)conf dans:(NSWindow *)groupe
{
    if (!(self = [super init])) return nil;
    if (!conf) {
        conf = [WKWebViewConfiguration new];
        conf.applicationNameForUserAgent = @"Version/26.0 Safari/605.1.15";
        conf.preferences.elementFullscreenEnabled = YES;
    }
    NSRect r = NSMakeRect(0, 0, 1200, 800);
    NSWindow *w = [[NSWindow alloc] initWithContentRect:r styleMask:1 | 2 | 4 | 8 backing:2 defer:NO];
    w.releasedWhenClosed = NO;
    w.delegate = self;
    w.title = T(@"Nouvel onglet", @"New Tab");
    w.minSize = (NSSize){520, 320};
    w.tabbingIdentifier = @"navigateur";
    w.tabbingMode = 1; /* toujours en onglets */
    self.fenetre = w;

    self.recule = [self bouton:@"chevron.left" aide:T(@"Page précédente", @"Previous Page") action:@selector(recule:)];
    self.avance = [self bouton:@"chevron.right" aide:T(@"Page suivante", @"Next Page") action:@selector(avance:)];
    self.recharge = [self bouton:@"arrow.clockwise" aide:T(@"Recharger la page", @"Reload Page") action:@selector(recharge:)];
    NSTextField *c = [Champ textFieldWithString:@""];
    c.placeholderString = T(@"Rechercher ou saisir une adresse", @"Search or enter an address");
    c.bezelStyle = 1; /* arrondi */
    c.font = [NSFont systemFontOfSize:13];
    c.target = self;
    c.action = @selector(valide:);
    self.champ = c;
    NSToolbar *t = [[NSToolbar alloc] initWithIdentifier:@"navigateur"];
    t.delegate = self;
    t.displayMode = 2; /* icônes seules */
    t.allowsUserCustomization = NO;
    w.titleVisibility = 1; /* le titre est sur l'onglet */
    w.toolbarStyle = 3;
    w.toolbar = t;

    NSView *fond = [[NSView alloc] initWithFrame:r];
    WKWebView *v = [[WKWebView alloc] initWithFrame:r configuration:conf];
    v.autoresizingMask = 2 | 16;
    v.navigationDelegate = self;
    v.UIDelegate = self;
    v.allowsBackForwardNavigationGestures = YES;
    v.allowsMagnification = YES;
    for (NSString *k in @[@"estimatedProgress", @"title", @"URL", @"loading", @"canGoBack", @"canGoForward"]) [v addObserver:self forKeyPath:k options:0 context:nil];
    [fond addSubview:v];
    self.web = v;
    NSView *b = [[NSView alloc] initWithFrame:NSMakeRect(0, 797, 0, 3)]; /* progression */
    b.autoresizingMask = 8;
    b.wantsLayer = YES;
    b.layer.backgroundColor = [NSColor controlAccentColor].CGColor;
    b.hidden = YES;
    [fond addSubview:b];
    self.barre = b;
    w.contentView = fond;
    [pages addObject:self];
    if (groupe) [groupe addTabbedWindow:w ordered:1];
    else [w center];
    [w makeKeyAndOrderFront:nil];
    [self rafraichit];
    return self;
}

/* barre d'outils */
- (NSArray *)toolbarDefaultItemIdentifiers:(NSToolbar *)t { return @[@"recule", @"avance", @"recharge", @"champ", @"plus"]; }
- (NSArray *)toolbarAllowedItemIdentifiers:(NSToolbar *)t { return [self toolbarDefaultItemIdentifiers:t]; }
- (NSToolbarItem *)toolbar:(NSToolbar *)t itemForItemIdentifier:(NSString *)i willBeInsertedIntoToolbar:(BOOL)f
{
    NSToolbarItem *o = [[NSToolbarItem alloc] initWithItemIdentifier:i];
    if ([i isEqualToString:@"recule"]) { o.view = self.recule; o.label = T(@"Précédent", @"Back"); }
    else if ([i isEqualToString:@"avance"]) { o.view = self.avance; o.label = T(@"Suivant", @"Forward"); }
    else if ([i isEqualToString:@"recharge"]) { o.view = self.recharge; o.label = T(@"Recharger", @"Reload"); }
    else if ([i isEqualToString:@"champ"]) { o.view = self.champ; o.label = T(@"Adresse", @"Address"); o.visibilityPriority = 1000; o.minSize = (NSSize){240, 28}; o.maxSize = (NSSize){4000, 28}; }
    else { o.view = [self bouton:@"plus" aide:T(@"Nouvel onglet", @"New Tab") action:@selector(newWindowForTab:)]; o.label = T(@"Nouvel onglet", @"New Tab"); }
    return o;
}

- (void)rafraichit
{
    WKWebView *v = self.web;
    self.recule.enabled = v.canGoBack;
    self.avance.enabled = v.canGoForward;
    NSString *t = v.title;
    self.fenetre.title = t.length ? t : v.URL.host.length ? v.URL.host : T(@"Nouvel onglet", @"New Tab");
    if (![self.champ currentEditor]) self.champ.stringValue = v.URL && ![v.URL.absoluteString isEqualToString:@"about:blank"] ? v.URL.absoluteString : @"";
    double p = v.estimatedProgress;
    NSRect b = self.fenetre.contentView.bounds;
    self.barre.frame = NSMakeRect(0, b.size.height - 3, b.size.width * p, 3);
    self.barre.hidden = !v.loading;
}
- (void)observeValueForKeyPath:(NSString *)k ofObject:(id)o change:(NSDictionary *)c context:(void *)x { [self rafraichit]; }

- (void)ouvre:(NSURL *)u
{
    if (!u) return;
    if ([u.scheme isEqualToString:@"file"]) [self.web loadFileURL:u allowingReadAccessToURL:u];
    else [self.web loadRequest:[NSURLRequest requestWithURL:u]];
}
- (void)valide:(id)s
{
    NSURL *u = adresse(self.champ.stringValue);
    if (!u) return;
    [self.fenetre makeFirstResponder:self.web];
    [self ouvre:u];
}
- (void)recule:(id)s { [self.web goBack]; }
- (void)avance:(id)s { [self.web goForward]; }
- (void)recharge:(id)s { if (self.web.URL) [self.web reload]; else [self valide:nil]; }
- (void)arrete:(id)s { [self.web stopLoading]; }
- (void)accueil:(id)s { [self ouvre:[NSURL URLWithString:ACCUEIL]]; }
- (void)vaAdresse:(id)s { [self.champ selectText:nil]; }
- (void)agrandit:(id)s { if (self.web.pageZoom < 4) self.web.pageZoom *= 1.15; }
- (void)reduit:(id)s { if (self.web.pageZoom > .3) self.web.pageZoom /= 1.15; }
- (void)tailleReelle:(id)s { self.web.pageZoom = 1; }
- (void)newWindowForTab:(id)s
{
    Page *p = [[Page alloc] initAvec:nil dans:self.fenetre];
    [p ouvre:[NSURL URLWithString:ACCUEIL]];
    [p vaAdresse:nil];
}

/* bandeau du bas : recherche dans la page, téléchargements */
- (void)bandeauFerme:(id)s { [self.bandeau removeFromSuperview]; self.bandeau = nil; self.cherche = nil; [self taille]; [self.fenetre makeFirstResponder:self.web]; }
- (void)taille
{
    NSRect b = self.fenetre.contentView.bounds;
    CGFloat h = self.bandeau ? 36 : 0;
    self.web.frame = NSMakeRect(0, h, b.size.width, b.size.height - h);
}
- (NSView *)nouveauBandeau
{
    if (self.bandeau) [self bandeauFerme:nil];
    NSRect b = self.fenetre.contentView.bounds;
    NSView *v = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, b.size.width, 36)];
    v.autoresizingMask = 2 | 32;
    NSButton *x = [self bouton:@"xmark" aide:T(@"Fermer", @"Close") action:@selector(bandeauFerme:)];
    x.frame = NSMakeRect(b.size.width - 40, 5, 30, 26);
    x.autoresizingMask = 1;
    [v addSubview:x];
    [self.fenetre.contentView addSubview:v];
    self.bandeau = v;
    [self taille];
    return v;
}
- (void)chercheDansPage:(id)s
{
    NSView *v = [self nouveauBandeau];
    NSTextField *c = [NSTextField textFieldWithString:@""];
    c.placeholderString = T(@"Rechercher dans la page", @"Find in page");
    c.frame = NSMakeRect(12, 6, 280, 24);
    c.target = self;
    c.action = @selector(chercheSuivant:);
    [v addSubview:c];
    NSTextField *e = [NSTextField labelWithString:@""];
    e.frame = NSMakeRect(304, 9, 300, 18);
    e.textColor = [NSColor secondaryLabelColor];
    [v addSubview:e];
    self.cherche = c;
    self.etat = e;
    [self.fenetre makeFirstResponder:c];
}
- (void)chercheSens:(BOOL)arriere
{
    if (!self.cherche) { [self chercheDansPage:nil]; return; }
    if (!self.cherche.stringValue.length) return;
    WKFindConfiguration *f = [WKFindConfiguration new];
    f.backwards = arriere;
    f.wraps = YES;
    NSTextField *e = self.etat;
    [self.web findString:self.cherche.stringValue withConfiguration:f completionHandler:^(WKFindResult *r) { e.stringValue = r.matchFound ? @"" : T(@"Introuvable", @"Not found"); }];
}
- (void)chercheSuivant:(id)s { [self chercheSens:NO]; }
- (void)cherchePrecedent:(id)s { [self chercheSens:YES]; }

/* navigation */
- (void)webView:(WKWebView *)v decidePolicyForNavigationAction:(WKNavigationAction *)a decisionHandler:(void (^)(NSInteger))h
{
    if (a.shouldPerformDownload && ![a.request.URL.scheme isEqualToString:@"blob"]) { /* la réponse « télécharger » (2) reste sans effet ici */
        h(0);
        [v startDownloadUsingRequest:a.request completionHandler:^(WKDownload *d) { NSLog(@"téléchargement commencé"); d.delegate = self; }];
        return;
    }
    if (a.shouldPerformDownload) { h(2); return; }
    if (a.navigationType == 0 && ((a.modifierFlags & CMD) || a.buttonNumber == 2) && a.request.URL) { /* cmd-clic, clic du milieu : nouvel onglet */
        h(0);
        [[[Page alloc] initAvec:nil dans:self.fenetre] ouvre:a.request.URL];
        return;
    }
    h(1);
}
- (void)webView:(WKWebView *)v decidePolicyForNavigationResponse:(WKNavigationResponse *)r decisionHandler:(void (^)(NSInteger))h
{
    BOOL joint = NO;
    if ([r.response isKindOfClass:[NSHTTPURLResponse class]])
        joint = [[(NSHTTPURLResponse *)r.response valueForHTTPHeaderField:@"Content-Disposition"].lowercaseString hasPrefix:@"attachment"];
    h(r.canShowMIMEType && !joint ? 1 : 2);
}
- (void)echec:(NSError *)e
{
    if (([e.domain isEqualToString:@"NSURLErrorDomain"] && e.code == -999) || ([e.domain isEqualToString:@"WebKitErrorDomain"] && e.code == 102)) return; /* annulé, devenu téléchargement */
    NSLog(@"échec de chargement : %@ %ld", e.domain, (long)e.code);
    NSURL *u = self.web.URL;
    id s = [e.userInfo objectForKey:@"NSErrorFailingURLStringKey"];
    [self.web loadHTMLString:[NSString stringWithFormat:@"<meta charset=utf-8><title>%@</title><style>:root{color-scheme:light dark}body{font:15px -apple-system;max-width:34em;margin:18vh auto;padding:0 2em}h1{font-size:24px}p{line-height:1.5}</style>"
        "<h1>%@</h1><p>%@</p><p style=\"opacity:.6;word-break:break-all\">%@</p>", T(@"Page inaccessible", @"Page unavailable"), T(@"Impossible d’ouvrir la page", @"Can’t open the page"), echappe(e.localizedDescription), s ? echappe(s) : @""] baseURL:u];
}
- (void)webView:(WKWebView *)v didFailProvisionalNavigation:(WKNavigation *)n withError:(NSError *)e { [self echec:e]; }
- (void)webView:(WKWebView *)v didFinishNavigation:(WKNavigation *)n { NSLog(@"page chargée : %@", v.title); }
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)v { NSLog(@"le processus de la page s'est arrêté"); }

/* téléchargements, dans ~/Downloads */
- (void)webView:(WKWebView *)v navigationAction:(WKNavigationAction *)a didBecomeDownload:(WKDownload *)d { NSLog(@"téléchargement commencé"); d.delegate = self; }
- (void)webView:(WKWebView *)v navigationResponse:(WKNavigationResponse *)r didBecomeDownload:(WKDownload *)d { NSLog(@"téléchargement commencé"); d.delegate = self; }
- (void)download:(WKDownload *)d decideDestinationUsingResponse:(NSURLResponse *)r suggestedFilename:(NSString *)nom completionHandler:(void (^)(NSURL *))h
{
    NSString *dossier = [NSHomeDirectory() stringByAppendingPathComponent:@"Downloads"], *base = nom.lastPathComponent;
    if (!base.length) base = T(@"téléchargement", @"download");
    NSString *p = [dossier stringByAppendingPathComponent:base];
    for (int i = 2; [[NSFileManager defaultManager] fileExistsAtPath:p]; i++) {
        NSString *ext = base.pathExtension;
        p = [dossier stringByAppendingPathComponent:[NSString stringWithFormat:ext.length ? @"%@ %d.%@" : @"%@ %d", base.stringByDeletingPathExtension, i, ext]];
    }
    self.telecharge = [NSURL fileURLWithPath:p];
    NSLog(@"téléchargement vers %@", p);
    [self annonce:[NSString stringWithFormat:T(@"Téléchargement de « %@ »…", @"Downloading “%@”…"), p.lastPathComponent] bouton:NO];
    h(self.telecharge);
}
- (void)annonce:(NSString *)t bouton:(BOOL)b
{
    NSView *v = [self nouveauBandeau];
    NSTextField *e = [NSTextField labelWithString:t];
    e.frame = NSMakeRect(12, 9, 560, 18);
    [v addSubview:e];
    if (!b) return;
    NSButton *m = [NSButton buttonWithTitle:T(@"Afficher dans le Finder", @"Show in Finder") target:self action:@selector(montre:)];
    m.frame = NSMakeRect(580, 4, 190, 28);
    [v addSubview:m];
}
- (void)downloadDidFinish:(WKDownload *)d { NSLog(@"téléchargement terminé"); [self annonce:[NSString stringWithFormat:T(@"« %@ » est dans Téléchargements.", @"“%@” is in Downloads."), self.telecharge.path.lastPathComponent] bouton:YES]; }
- (void)download:(WKDownload *)d didFailWithError:(NSError *)e resumeData:(id)r { NSLog(@"échec de téléchargement : %@ %ld", e.domain, (long)e.code); [self annonce:[T(@"Échec du téléchargement : ", @"Download failed: ") stringByAppendingString:e.localizedDescription] bouton:NO]; }
- (void)montre:(id)s { if (self.telecharge) [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[self.telecharge]]; }

/* demandes des pages */
- (WKWebView *)webView:(WKWebView *)v createWebViewWithConfiguration:(WKWebViewConfiguration *)c forNavigationAction:(WKNavigationAction *)a windowFeatures:(WKWindowFeatures *)f
{
    return [[Page alloc] initAvec:c dans:self.fenetre].web;
}
- (void)webViewDidClose:(WKWebView *)v { [self.fenetre close]; }
- (NSAlert *)alerte:(NSString *)m de:(WKFrameInfo *)f
{
    NSAlert *a = [NSAlert new];
    a.messageText = [NSString stringWithFormat:T(@"Message de %@", @"Message from %@"), f.request.URL.host.length ? f.request.URL.host : T(@"la page", @"the page")];
    a.informativeText = m;
    [a addButtonWithTitle:@"OK"];
    return a;
}
- (void)webView:(WKWebView *)v runJavaScriptAlertPanelWithMessage:(NSString *)m initiatedByFrame:(WKFrameInfo *)f completionHandler:(void (^)(void))h
{
    [[self alerte:m de:f] beginSheetModalForWindow:self.fenetre completionHandler:^(NSInteger r) { h(); }];
}
- (void)webView:(WKWebView *)v runJavaScriptConfirmPanelWithMessage:(NSString *)m initiatedByFrame:(WKFrameInfo *)f completionHandler:(void (^)(BOOL))h
{
    NSAlert *a = [self alerte:m de:f];
    [a addButtonWithTitle:T(@"Annuler", @"Cancel")];
    [a beginSheetModalForWindow:self.fenetre completionHandler:^(NSInteger r) { h(r == 1000); }];
}
- (void)webView:(WKWebView *)v runJavaScriptTextInputPanelWithPrompt:(NSString *)m defaultText:(NSString *)d initiatedByFrame:(WKFrameInfo *)f completionHandler:(void (^)(NSString *))h
{
    NSAlert *a = [self alerte:m de:f];
    [a addButtonWithTitle:T(@"Annuler", @"Cancel")];
    NSTextField *c = [NSTextField textFieldWithString:d ? d : @""];
    c.frame = NSMakeRect(0, 0, 260, 24);
    a.accessoryView = c;
    [a beginSheetModalForWindow:self.fenetre completionHandler:^(NSInteger r) { h(r == 1000 ? c.stringValue : nil); }];
}
- (void)webView:(WKWebView *)v runOpenPanelWithParameters:(WKOpenPanelParameters *)p initiatedByFrame:(WKFrameInfo *)f completionHandler:(void (^)(NSArray *))h
{
    NSOpenPanel *o = [NSOpenPanel openPanel];
    o.allowsMultipleSelection = p.allowsMultipleSelection;
    o.canChooseDirectories = p.allowsDirectories;
    [o beginSheetModalForWindow:self.fenetre completionHandler:^(NSInteger r) { h(r == 1 ? o.URLs : nil); }];
}

- (void)windowWillClose:(NSNotification *)n
{
    for (NSString *k in @[@"estimatedProgress", @"title", @"URL", @"loading", @"canGoBack", @"canGoForward"]) [self.web removeObserver:self forKeyPath:k];
    [self.web stopLoading];
    [self.web removeFromSuperview];
    [pages removeObject:self];
}
@end

@interface Appli : NSObject @end
@implementation Appli
- (void)nouveau:(id)s
{
    Page *a = page_active();
    if (a) { [a newWindowForTab:nil]; return; }
    Page *p = [[Page alloc] initAvec:nil dans:nil];
    [p ouvre:[NSURL URLWithString:ACCUEIL]];
}
- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    NSArray<NSString *> *a = [NSProcessInfo processInfo].arguments;
    NSURL *u = a.count > 1 && ![a[1] hasPrefix:@"-"] ? adresse(a[1]) : nil;
    if (pages.count) return; /* déjà ouvert par application:openURLs: */
    [[[Page alloc] initAvec:nil dans:nil] ouvre:u ? u : [NSURL URLWithString:ACCUEIL]];
    [[NSApplication sharedApplication] activateIgnoringOtherApps:YES];
}
- (void)application:(id)app openURLs:(NSArray<NSURL *> *)l
{
    for (NSUInteger i = 0; i < l.count; i++) [[[Page alloc] initAvec:nil dans:page_active().fenetre] ouvre:l[i]];
}
- (BOOL)applicationShouldHandleReopen:(id)a hasVisibleWindows:(BOOL)v { if (!v) [self nouveau:nil]; return YES; }
/* commandes des menus : pour la page au premier plan */
- (BOOL)respondsToSelector:(SEL)s { return [super respondsToSelector:s]; }
- (id)page { return page_active(); }
#define VERS(nom) - (void)p_##nom:(id)s { [page_active() nom:s]; }
VERS(recule) VERS(avance) VERS(recharge) VERS(arrete) VERS(accueil) VERS(vaAdresse) VERS(agrandit) VERS(reduit) VERS(tailleReelle) VERS(chercheDansPage) VERS(chercheSuivant) VERS(cherchePrecedent)
@end

static void entree(NSMenu *m, NSString *t, SEL a, NSString *k, NSUInteger mod, id cible)
{
    NSMenuItem *i = [m addItemWithTitle:t action:a keyEquivalent:k];
    if (mod) i.keyEquivalentModifierMask = mod;
    if (cible) i.target = cible;
}
static NSMenu *menu(NSMenu *barre, NSString *t)
{
    NSMenu *m = [[NSMenu alloc] initWithTitle:t];
    [barre addItemWithTitle:t action:(SEL)0 keyEquivalent:@""].submenu = m;
    return m;
}

int main(void)
{
    @autoreleasepool {
        static Appli *d;
        NSApplication *app = [NSApplication sharedApplication];
        pages = [NSMutableArray new];
        d = [Appli new];
        app.delegate = d;
        [app setActivationPolicy:0];
        NSMenu *b = [[NSMenu alloc] initWithTitle:@""], *m = menu(b, @"Navigateur");
        entree(m, T(@"À propos de Navigateur", @"About Navigateur"), @selector(orderFrontStandardAboutPanel:), @"", 0, nil);
        [m addItem:[NSMenuItem separatorItem]];
        entree(m, T(@"Masquer Navigateur", @"Hide Navigateur"), @selector(hide:), @"h", 0, nil);
        entree(m, T(@"Masquer les autres", @"Hide Others"), @selector(hideOtherApplications:), @"h", CMD | ALT, nil);
        entree(m, T(@"Tout afficher", @"Show All"), @selector(unhideAllApplications:), @"", 0, nil);
        [m addItem:[NSMenuItem separatorItem]];
        entree(m, T(@"Quitter Navigateur", @"Quit Navigateur"), @selector(terminate:), @"q", 0, nil);
        m = menu(b, T(@"Fichier", @"File"));
        entree(m, T(@"Nouvel onglet", @"New Tab"), @selector(nouveau:), @"t", 0, d);
        entree(m, T(@"Ouvrir une adresse…", @"Open Location…"), @selector(p_vaAdresse:), @"l", 0, d);
        [m addItem:[NSMenuItem separatorItem]];
        entree(m, T(@"Fermer l’onglet", @"Close Tab"), @selector(performClose:), @"w", 0, nil);
        m = menu(b, T(@"Édition", @"Edit"));
        entree(m, T(@"Annuler", @"Undo"), @selector(undo:), @"z", 0, nil);
        entree(m, T(@"Rétablir", @"Redo"), @selector(redo:), @"z", CMD | MAJ, nil);
        [m addItem:[NSMenuItem separatorItem]];
        entree(m, T(@"Couper", @"Cut"), @selector(cut:), @"x", 0, nil);
        entree(m, T(@"Copier", @"Copy"), @selector(copy:), @"c", 0, nil);
        entree(m, T(@"Coller", @"Paste"), @selector(paste:), @"v", 0, nil);
        entree(m, T(@"Tout sélectionner", @"Select All"), @selector(selectAll:), @"a", 0, nil);
        [m addItem:[NSMenuItem separatorItem]];
        entree(m, T(@"Rechercher dans la page…", @"Find in Page…"), @selector(p_chercheDansPage:), @"f", 0, d);
        entree(m, T(@"Occurrence suivante", @"Find Next"), @selector(p_chercheSuivant:), @"g", 0, d);
        entree(m, T(@"Occurrence précédente", @"Find Previous"), @selector(p_cherchePrecedent:), @"g", CMD | MAJ, d);
        m = menu(b, T(@"Présentation", @"View"));
        entree(m, T(@"Recharger la page", @"Reload Page"), @selector(p_recharge:), @"r", 0, d);
        entree(m, T(@"Arrêter", @"Stop"), @selector(p_arrete:), @".", 0, d);
        [m addItem:[NSMenuItem separatorItem]];
        entree(m, T(@"Agrandir", @"Zoom In"), @selector(p_agrandit:), @"+", 0, d);
        entree(m, T(@"Réduire", @"Zoom Out"), @selector(p_reduit:), @"-", 0, d);
        entree(m, T(@"Taille réelle", @"Actual Size"), @selector(p_tailleReelle:), @"0", 0, d);
        [m addItem:[NSMenuItem separatorItem]];
        entree(m, T(@"Plein écran", @"Full Screen"), @selector(toggleFullScreen:), @"f", CMD | CTRL, nil);
        m = menu(b, T(@"Historique", @"History"));
        entree(m, T(@"Page précédente", @"Previous Page"), @selector(p_recule:), @"[", 0, d);
        entree(m, T(@"Page suivante", @"Next Page"), @selector(p_avance:), @"]", 0, d);
        entree(m, T(@"Accueil", @"Home"), @selector(p_accueil:), @"H", CMD | MAJ, d);
        m = menu(b, T(@"Fenêtre", @"Window"));
        entree(m, T(@"Placer dans le Dock", @"Minimize"), @selector(performMiniaturize:), @"m", 0, nil);
        entree(m, T(@"Onglet suivant", @"Next Tab"), @selector(selectNextTab:), @"\t", CTRL, nil);
        entree(m, T(@"Onglet précédent", @"Previous Tab"), @selector(selectPreviousTab:), @"\t", CTRL | MAJ, nil);
        app.windowsMenu = m;
        app.mainMenu = b;
        [app run];
    }
    return 0;
}
