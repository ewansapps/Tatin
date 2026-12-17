#!/usr/bin/env python3
"""Launcher macOS : démarrer et arrêter macOS, lancer, installer et désinstaller des applications, et choisir celles
qui apparaissent dans le menu d'applications de Linux."""
import shutil, sys, tempfile, threading, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import gi
gi.require_version('Gtk', '4.0')
gi.require_version('Adw', '1')
from gi.repository import Adw, Gdk, Gio, GLib, Gtk, Pango
import catalogue, installation, session, types_fichiers

TRAVAIL = catalogue.BIN / 'donnees/installation'
STYLE = '''
.tuile { padding: 12px 6px 10px 6px; border-radius: 16px; }
.tuile.defaut image { opacity: .45; }
.tuile.occupe image { opacity: .3; }
.point { background: @success_color; border-radius: 99px; min-width: 8px; min-height: 8px; }
.etat { padding: 14px 18px; }
.voyant { border-radius: 99px; min-width: 12px; min-height: 12px; background: alpha(currentColor, .3); }
.voyant.marche { background: @success_color; }
.voyant.attente { background: @warning_color; }
.depot { border: 3px dashed @accent_color; border-radius: 18px; background: alpha(@accent_bg_color, .12); }
'''
TEXTES = {
    session.ETEINT: ('macOS est arrêté', 'Il démarre tout seul quand tu ouvres une application (30 à 60 secondes)'),
    session.DEMARRAGE: ('macOS démarre…', 'Encore quelques instants'),
    session.ARRET: ('macOS s’arrête…', 'Quelques secondes'),
    session.BUREAU: ('Le bureau macOS est ouvert', 'Les applications s’ouvriront dans sa fenêtre'),
    session.AUTRE: ('macOS est utilisé depuis un terminal', 'Arrête-le depuis ce terminal'),
}


def en_fond(travail, suite=None):
    """Exécute travail() dans un fil, puis suite(résultat) dans l'interface."""
    def f():
        try:
            r = travail()
        except installation.Refus as e:
            r = e
        except Exception as e:
            r = installation.Refus(f'Erreur inattendue : {e}')
        if suite:
            GLib.idle_add(lambda: suite(r) and False)
    threading.Thread(target=f, daemon=True).start()


def image(app, taille):
    i = Gtk.Image(pixel_size=taille, icon_name='application-x-executable')
    f = app.icone()
    if f:
        i.set_from_file(str(f))
    return i


class Tuile(Gtk.FlowBoxChild):
    def __init__(self, fen, app):
        super().__init__(focusable=False)
        self.app, self.fen = app, fen
        self.attente = 0
        self.bouton = Gtk.Button(css_classes=['flat', 'tuile'], tooltip_text=app.defaut or app.nom)
        if app.defaut:
            self.bouton.add_css_class('defaut')
        b = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        o = Gtk.Overlay(child=image(app, 76), halign=Gtk.Align.CENTER)
        self.tourne = Adw.Spinner(halign=Gtk.Align.CENTER, valign=Gtk.Align.CENTER, width_request=40, height_request=40, visible=False)
        o.add_overlay(self.tourne)
        b.append(o)
        t = Gtk.Label(label=app.nom, ellipsize=Pango.EllipsizeMode.END, lines=2, wrap=True, wrap_mode=Pango.WrapMode.WORD_CHAR,
                      justify=Gtk.Justification.CENTER, max_width_chars=13, width_chars=13)
        b.append(t)
        self.point = Gtk.Box(css_classes=['point'], halign=Gtk.Align.CENTER, opacity=0)
        b.append(self.point)
        self.bouton.set_child(b)
        self.bouton.connect('clicked', lambda *_: fen.lancer(self))
        self.set_child(self.bouton)
        g = Gio.SimpleActionGroup()
        for nom, f in (('ouvrir', lambda: fen.lancer(self)), ('fichier', lambda: fen.ouvrir_fichier(self)), ('desinstaller', lambda: fen.desinstaller(app))):
            a = Gio.SimpleAction.new(nom)
            a.connect('activate', lambda *_, f=f: f())
            g.add_action(a)
        self.menu = Gio.SimpleAction.new_stateful('menu', None, GLib.Variant('b', app.dans_menu))
        self.menu.connect('change-state', lambda _, v: fen.choisir(app, v.get_boolean()))
        g.add_action(self.menu)
        self.insert_action_group('tuile', g)
        clic = Gtk.GestureClick(button=3)
        clic.connect('pressed', self.contexte)
        self.bouton.add_controller(clic)

    def contexte(self, _, n, x, y):
        m, s = Gio.Menu(), Gio.Menu()
        s.append('Ouvrir', 'tuile.ouvrir')
        if types_fichiers.a_declarer(self.app.types):
            s.append('Ouvrir un fichier…', 'tuile.fichier')
        s.append('Afficher dans le menu de Linux', 'tuile.menu')
        m.append_section(None, s)
        if self.app.installee:
            s = Gio.Menu()
            s.append('Désinstaller…', 'tuile.desinstaller')
            m.append_section(None, s)
        p = Gtk.PopoverMenu(menu_model=m, has_arrow=False, halign=Gtk.Align.START)
        p.set_parent(self.bouton)
        r = Gdk.Rectangle()
        r.x, r.y, r.width, r.height = int(x), int(y), 1, 1
        p.set_pointing_to(r)
        p.connect('closed', lambda p: GLib.idle_add(lambda: p.unparent() and False))
        p.popup()

    def occupe(self, oui):
        self.attente = time.monotonic() + 120 if oui else 0
        self.tourne.set_visible(oui)
        (self.bouton.add_css_class if oui else self.bouton.remove_css_class)('occupe')


class Fenetre(Adw.ApplicationWindow):
    def __init__(self, application):
        super().__init__(application=application, title='Launcher macOS', default_width=920, default_height=720, width_request=380, height_request=420)
        self.etat, self.tuiles, self.rangs, self.rangs_ouvre, self.ferme = None, [], {}, {}, False
        self.verifie_en_cours = False

        entete = Adw.HeaderBar()
        self.pile = Adw.ViewStack()
        entete.set_title_widget(Adw.ViewSwitcher(stack=self.pile, policy=Adw.ViewSwitcherPolicy.WIDE))
        ajout = Gtk.Button(tooltip_text='Installer une application (.dmg, .pkg, .zip)', child=Adw.ButtonContent(icon_name='list-add-symbolic', label='Installer'))
        ajout.connect('clicked', lambda *_: self.choisir_fichier())
        entete.pack_start(ajout)
        self.loupe = Gtk.ToggleButton(icon_name='system-search-symbolic', tooltip_text='Rechercher (Ctrl+F)')
        m = Gio.Menu()
        m.append('Montrer les applications qui ne marchent pas encore', 'win.defauts')
        entete.pack_end(Gtk.MenuButton(icon_name='open-menu-symbolic', menu_model=m, tooltip_text='Menu'))
        entete.pack_end(self.loupe)
        self.defauts = Gio.SimpleAction.new_stateful('defauts', None, GLib.Variant('b', False))
        self.defauts.connect('change-state', lambda a, v: (a.set_state(v), self.filtrer()))
        self.add_action(self.defauts)

        self.cherche = Gtk.SearchEntry(placeholder_text='Rechercher une application', hexpand=True)
        self.cherche.connect('search-changed', lambda *_: self.filtrer())
        self.cherche.connect('activate', lambda *_: self.ouvrir_premiere())
        barre = Gtk.SearchBar(child=Adw.Clamp(child=self.cherche, maximum_size=420))
        barre.connect_entry(self.cherche)
        barre.set_key_capture_widget(self)
        self.loupe.bind_property('active', barre, 'search-mode-enabled', 1 | 2)
        r = Gtk.ShortcutController(scope=Gtk.ShortcutScope.GLOBAL)
        r.add_shortcut(Gtk.Shortcut.new(Gtk.ShortcutTrigger.parse_string('<Control>f'), Gtk.CallbackAction.new(lambda *_: self.loupe.set_active(not self.loupe.get_active()) or True)))
        self.add_controller(r)

        # état de macOS
        e = Gtk.Box(spacing=14, css_classes=['card', 'etat'])
        self.voyant = Gtk.Box(css_classes=['voyant'], valign=Gtk.Align.CENTER)
        e.append(self.voyant)
        t = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, hexpand=True, valign=Gtk.Align.CENTER)
        self.titre = Gtk.Label(xalign=0, css_classes=['heading'], ellipsize=Pango.EllipsizeMode.END)
        self.detail = Gtk.Label(xalign=0, css_classes=['dim-label', 'caption'], wrap=True)
        t.append(self.titre)
        t.append(self.detail)
        e.append(t)
        self.patience = Adw.Spinner(visible=False, width_request=24, height_request=24)
        e.append(self.patience)
        self.b_bureau = Gtk.Button(label='Ouvrir le bureau', valign=Gtk.Align.CENTER, tooltip_text='Tout le bureau macOS, avec le Dock et le Finder, dans une seule fenêtre')
        self.b_bureau.connect('clicked', lambda *_: self.commande(session.demarrer_bureau))
        self.b_demarrer = Gtk.Button(label='Démarrer', valign=Gtk.Align.CENTER, css_classes=['suggested-action'],
                                     tooltip_text='Démarre macOS en arrière-plan : les applications s’ouvriront ensuite tout de suite')
        self.b_demarrer.connect('clicked', lambda *_: self.commande(session.demarrer))
        self.b_arreter = Gtk.Button(label='Arrêter', valign=Gtk.Align.CENTER, css_classes=['destructive-action'])
        self.b_arreter.connect('clicked', lambda *_: self.arreter())
        for b in (self.b_bureau, self.b_demarrer, self.b_arreter):
            e.append(b)

        # page 1 : applications
        page = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=18, margin_top=12, margin_bottom=24, margin_start=18, margin_end=18)
        page.append(e)
        self.sections = []
        for titre in ('Applications installées', 'Fournies avec macOS'):
            b = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
            b.append(Gtk.Label(label=titre, xalign=0, css_classes=['title-4'], margin_start=6))
            f = Gtk.FlowBox(selection_mode=Gtk.SelectionMode.NONE, homogeneous=True, min_children_per_line=2, max_children_per_line=12, column_spacing=4, row_spacing=4)
            f.set_filter_func(self.visible)
            b.append(f)
            page.append(b)
            self.sections.append((b, f))
        self.vide = Adw.StatusPage(icon_name='system-search-symbolic', title='Aucune application trouvée', visible=False, vexpand=True)
        page.append(self.vide)
        defil = Gtk.ScrolledWindow(child=Adw.Clamp(child=page, maximum_size=1300), hscrollbar_policy=Gtk.PolicyType.NEVER, vexpand=True)
        self.pile.add_titled_with_icon(defil, 'apps', 'Applications', 'view-app-grid-symbolic')

        # page 2 : menu de Linux
        self.page_menu = Adw.PreferencesPage()
        self.groupe = Adw.PreferencesGroup(title='Applications du menu de Linux')
        tout = self.b_retirer = Gtk.Button(label='Tout retirer', valign=Gtk.Align.CENTER, css_classes=['flat'])
        tout.connect('clicked', lambda *_: self.tout_retirer())
        self.groupe.set_header_suffix(tout)
        self.page_menu.add(self.groupe)
        self.pile.add_titled_with_icon(self.page_menu, 'menu', 'Menu de Linux', 'view-list-symbolic')

        # page 3 : « Ouvrir avec » du gestionnaire de fichiers
        page = Adw.PreferencesPage()
        self.groupe_ouvre = Adw.PreferencesGroup(title='Ouvrir tes fichiers de Linux', description='Les applications cochées sont proposées par un clic droit '
            'sur un fichier, puis « Ouvrir avec ». Tes applications habituelles restent celles du double-clic.')
        page.add(self.groupe_ouvre)
        self.pile.add_titled_with_icon(page, 'ouvrir', 'Ouvrir avec', 'document-open-symbolic')

        v = Adw.ToolbarView()
        v.add_top_bar(entete)
        v.add_top_bar(barre)
        self.depot = Gtk.Box(css_classes=['depot'], visible=False, can_target=False, margin_top=12, margin_bottom=12, margin_start=12, margin_end=12)
        self.depot.append(Gtk.Label(label='Dépose ici le fichier à installer', css_classes=['title-2'], hexpand=True))
        o = Gtk.Overlay(child=self.pile)
        o.add_overlay(self.depot)
        self.bulles = Adw.ToastOverlay(child=o)
        v.set_content(self.bulles)
        self.set_content(v)
        d = Gtk.DropTarget.new(Gdk.FileList, Gdk.DragAction.COPY)
        d.connect('enter', lambda *_: self.depot.set_visible(True) or Gdk.DragAction.COPY)
        d.connect('leave', lambda *_: self.depot.set_visible(False))
        d.connect('drop', self.depose)
        self.add_controller(d)

        self.recharger()
        self.surveiller()
        GLib.timeout_add(1000, self.surveiller)
        self.connect('close-request', lambda *_: setattr(self, 'ferme', True))

    # ---- contenu

    def recharger(self):
        self.apps = catalogue.lister()
        for _, f in self.sections:
            f.remove_all()
        for r in self.rangs.values():
            self.groupe.remove(r)
        for r in self.rangs_ouvre.values():
            self.groupe_ouvre.remove(r)
        self.tuiles, self.rangs, self.rangs_ouvre = [], {}, {}
        for a in self.apps:
            t = Tuile(self, a)
            self.tuiles.append(t)
            self.sections[0 if a.installee else 1][1].append(t)
        for a in sorted(self.apps, key=lambda a: (not a.installee, a.nom.casefold())):
            r = Adw.SwitchRow(title=GLib.markup_escape_text(a.nom), subtitle=GLib.markup_escape_text(a.defaut or ''), active=a.dans_menu)
            r.add_prefix(image(a, 32))
            r.connect('notify::active', lambda r, _, a=a: self.choisir(a, r.get_active()))
            self.rangs[a.ident] = r
            self.groupe.add(r)
            if types_fichiers.a_declarer(a.types):
                r = Adw.SwitchRow(title=GLib.markup_escape_text(a.nom), subtitle=GLib.markup_escape_text(a.defaut or types_fichiers.resume(a.types)), active=a.ouvre_avec)
                r.add_prefix(image(a, 32))
                r.connect('notify::active', lambda r, _, a=a: self.choisir_ouvre(a, r.get_active()))
                self.rangs_ouvre[a.ident] = r
                self.groupe_ouvre.add(r)
        self.compter()
        self.filtrer()

    def visible(self, t):
        a, q = t.app, self.cherche.get_text().strip().casefold()
        return (not a.defaut or self.defauts.get_state().get_boolean() or a.dans_menu) and (not q or q in a.nom.casefold() or q in a.chemin.stem.casefold())

    def filtrer(self):
        total = 0
        for b, f in self.sections:
            f.invalidate_filter()
            n = sum(self.visible(t) for t in self.tuiles if t.get_parent() is f)
            b.set_visible(n > 0)
            total += n
        self.vide.set_visible(not total)
        for t in self.tuiles:
            self.rangs[t.app.ident].set_visible(self.visible(t))
            if t.app.ident in self.rangs_ouvre:
                self.rangs_ouvre[t.app.ident].set_visible(self.visible(t) or t.app.ouvre_avec)

    def ouvrir_premiere(self):
        for _, f in self.sections:
            for t in self.tuiles:
                if t.get_parent() is f and self.visible(t):
                    return self.lancer(t)

    def compter(self):
        n = sum(a.dans_menu for a in self.apps)
        self.b_retirer.set_sensitive(n > 0)
        self.groupe.set_description(f'{n or "Aucune"} application{"s" if n > 1 else ""} macOS dans le menu de Linux. Toutes restent disponibles dans ce Launcher.')

    def choisir(self, app, oui):
        if app.dans_menu != oui:
            app.regler(menu=oui)
            en_fond(catalogue.actualiser_menu)
        self.rangs[app.ident].set_active(oui)
        if app.ident in self.rangs_ouvre:
            self.rangs_ouvre[app.ident].set_active(app.ouvre_avec)
        for t in self.tuiles:
            if t.app is app:
                t.menu.set_state(GLib.Variant('b', oui))
        self.compter()

    def choisir_ouvre(self, app, oui):
        if app.ouvre_avec != oui:
            app.regler(ouvre=oui)
            en_fond(catalogue.actualiser_menu)

    def tout_retirer(self):
        for a in self.apps:
            self.choisir(a, False)

    # ---- macOS

    def surveiller(self):
        if self.ferme:
            return False
        if not self.verifie_en_cours:
            self.verifie_en_cours = True
            en_fond(lambda: (session.etat(), session.ouvertes(), session.arret_auto()), self.afficher_etat)
        return True

    def afficher_etat(self, r):
        self.verifie_en_cours = False
        if isinstance(r, installation.Refus):
            return
        e, ouvertes, auto = r
        self.etat, self.ouvertes = e, ouvertes if e == session.MARCHE else {}
        if e == session.MARCHE:
            n = len(self.ouvertes)
            titre = 'macOS est en marche'
            detail = (f'{n} application{"s" if n > 1 else ""} ouverte{"s" if n > 1 else ""}' if n else 'Aucune application ouverte') + \
                     (' · s’arrête tout seul une minute après la dernière' if auto else '')
        else:
            titre, detail = TEXTES[e]
        self.titre.set_label(titre)
        self.detail.set_label(detail)
        self.voyant.set_css_classes(['voyant'] + (['marche'] if e in (session.MARCHE, session.BUREAU) else ['attente'] if e != session.ETEINT else []))
        self.patience.set_visible(e in (session.DEMARRAGE, session.ARRET))
        self.b_demarrer.set_visible(e == session.ETEINT)
        self.b_bureau.set_visible(e == session.ETEINT)
        self.b_arreter.set_visible(e in (session.DEMARRAGE, session.MARCHE, session.BUREAU))
        for t in self.tuiles:
            la = t.app.ident in self.ouvertes
            t.point.set_opacity(la)
            if t.attente and (la or time.monotonic() > t.attente):
                t.occupe(False)

    def commande(self, f):
        self.b_demarrer.set_visible(False)
        self.b_bureau.set_visible(False)
        en_fond(f, lambda r: self.erreur('macOS n’a pas pu démarrer', r) if r else None)

    def arreter(self):
        if self.etat == session.MARCHE and self.ouvertes:
            self.question('Arrêter macOS ?', 'Ces applications seront fermées sans enregistrer : ' + ', '.join(sorted(self.ouvertes.values())) + '.',
                          'Arrêter', lambda: en_fond(session.arreter), danger=True)
        elif self.etat == session.BUREAU:
            self.question('Fermer le bureau macOS ?', 'Les applications ouvertes seront fermées sans enregistrer.', 'Fermer', lambda: en_fond(session.arreter), danger=True)
        else:
            en_fond(session.arreter)

    def ouvrir_fichier(self, t):
        f = Gtk.FileFilter(name=f'Fichiers pour {t.app.nom}')
        for m in types_fichiers.a_declarer(t.app.types):
            f.add_mime_type(m)
        tous = Gtk.FileFilter(name='Tous les fichiers')
        tous.add_pattern('*')
        l = Gio.ListStore.new(Gtk.FileFilter)
        l.append(f)
        l.append(tous)

        def fini(d, r):
            try:
                chemins = [x.get_path() for x in d.open_multiple_finish(r)]
            except GLib.Error:
                return # annulé
            self.lancer(t, [c for c in chemins if c])
        Gtk.FileDialog(title=f'Ouvrir avec {t.app.nom}', filters=l, default_filter=f).open_multiple(self, None, fini)

    def lancer(self, t, fichiers=()):
        if t.attente:
            return
        if self.etat == session.ARRET:
            self.bulle('macOS est en train de s’arrêter : l’application s’ouvrira juste après.')
        t.occupe(True)

        def fini(r):
            if r:
                t.occupe(False)
                self.erreur(f'« {t.app.nom} » ne s’est pas ouverte', r)
            elif self.etat == session.BUREAU:
                t.occupe(False)
        en_fond(lambda: session.ouvrir(t.app, fichiers), fini)

    # ---- installation

    def choisir_fichier(self):
        f = Gtk.FileFilter(name='Applications macOS (.dmg, .pkg, .zip, .tar)')
        for x in installation.EXTENSIONS:
            f.add_suffix(x[1:])
        l = Gio.ListStore.new(Gtk.FileFilter)
        l.append(f)
        d = Gtk.FileDialog(title='Choisir l’application à installer', filters=l, default_filter=f)
        tele = GLib.get_user_special_dir(GLib.UserDirectory.DIRECTORY_DOWNLOAD)
        if tele:
            d.set_initial_folder(Gio.File.new_for_path(tele))

        def fini(d, r):
            try:
                self.installer(d.open_finish(r).get_path())
            except GLib.Error:
                pass # annulé
        d.open(self, None, fini)

    def depose(self, _, fichiers, x, y):
        self.depot.set_visible(False)
        chemins = [f.get_path() for f in fichiers.get_files() if f.get_path()]
        if chemins:
            self.installer(chemins[0])
        if len(chemins) > 1:
            self.bulle('Une application à la fois : seul le premier fichier est pris.')
        return bool(chemins)

    def installer(self, chemin):
        if not chemin:
            return self.erreur('Fichier inaccessible', 'Copie d’abord ce fichier sur ton ordinateur.')
        attente = self.attendre(f'Lecture de « {Path(chemin).name} »…')
        TRAVAIL.mkdir(parents=True, exist_ok=True)
        tmp = tempfile.mkdtemp(dir=TRAVAIL)

        def lu(r):
            attente.force_close()
            if isinstance(r, installation.Refus) or not r[0]:
                nettoyer()
                return self.erreur('Installation impossible', str(r) if isinstance(r, installation.Refus) else '\n'.join(r[1]))
            self.confirmer(r[0], r[1], nettoyer)
        nettoyer = lambda: en_fond(lambda: shutil.rmtree(tmp, ignore_errors=True))
        en_fond(lambda: installation.preparer(chemin, tmp), lu)

    def confirmer(self, apps, refus, nettoyer):
        """Demande confirmation, installe les applications cochées."""
        g = Gtk.ListBox(selection_mode=Gtk.SelectionMode.NONE, css_classes=['boxed-list'])
        cases = []
        deja = {a.chemin.name: a for a in self.apps if a.installee}
        for a in apps:
            avant = deja.get(a.chemin.name)
            r = Adw.ActionRow(title=GLib.markup_escape_text(a.nom), subtitle=GLib.markup_escape_text(
                f'Version {a.version}' + (f', remplace la version {avant.version}' if avant else '')))
            r.add_prefix(image(a, 48))
            c = Gtk.CheckButton(active=True, valign=Gtk.Align.CENTER, visible=len(apps) > 1)
            r.add_suffix(c)
            cases.append((a, c))
            g.append(r)
        menu = Adw.SwitchRow(title='Afficher dans le menu de Linux', active=True)
        g.append(menu)
        texte = 'N’installe que des applications en qui tu as confiance : elles tournent avec tes droits.'
        if refus:
            texte += '\n\nIgnoré : ' + ' '.join(refus)

        def oui():
            choix = [a for a, c in cases if c.get_active()]
            occupees = [a.nom for a in choix if a.ident in self.ouvertes]
            if occupees or not choix:
                nettoyer()
                return self.erreur('Application ouverte', f'Ferme d’abord {", ".join(occupees)}, puis recommence.') if occupees else None
            attente, montrer = self.attendre('Installation…'), menu.get_active()

            def travail():
                r = [installation.installer(a) for a in choix]
                if montrer:
                    for a in r:
                        a.montrer()
                    catalogue.actualiser_menu()
                return r

            def fini(r):
                attente.force_close()
                nettoyer()
                self.recharger()
                if isinstance(r, installation.Refus):
                    return self.erreur('Installation impossible', str(r))
                ident = r[0].ident
                self.bulle(f'{", ".join(a.nom for a in r)} : installation terminée', 'Ouvrir',
                           lambda: next((self.lancer(t) for t in self.tuiles if t.app.ident == ident), None))
            en_fond(travail, fini)
        self.question('Installer cette application ?' if len(apps) == 1 else 'Installer ces applications ?', texte, 'Installer', oui, extra=g, non=nettoyer)

    def desinstaller(self, app):
        if app.ident in self.ouvertes:
            return self.erreur('Application ouverte', f'Ferme d’abord « {app.nom} », puis recommence.')

        def retirer(corbeille):
            def travail():
                if corbeille:
                    try:
                        Gio.File.new_for_path(str(app.chemin)).trash(None)
                    except GLib.Error:
                        return False # pas de corbeille sur ce disque
                else:
                    shutil.rmtree(app.chemin)
                app.cacher()
                catalogue.actualiser_menu()
                return True

            def fini(r):
                if r is False:
                    return self.question('Supprimer définitivement ?', f'« {app.nom} » ne peut pas aller dans la corbeille.', 'Supprimer', lambda: retirer(False), danger=True)
                self.recharger()
                if isinstance(r, installation.Refus):
                    return self.erreur('Désinstallation impossible', str(r))
                self.bulle(f'{app.nom} est ' + ('dans la corbeille' if corbeille else 'supprimée'))
            en_fond(travail, fini)
        self.question(f'Désinstaller « {app.nom} » ?', 'L’application ira dans la corbeille. Tes documents et ses réglages sont conservés.', 'Désinstaller', lambda: retirer(True), danger=True)

    # ---- dialogues

    def question(self, titre, texte, action, oui, danger=False, extra=None, non=None):
        d = Adw.AlertDialog(heading=titre, body=texte, close_response='non', default_response='oui' if not danger else 'non')
        d.add_response('non', 'Annuler')
        d.add_response('oui', action)
        d.set_response_appearance('oui', Adw.ResponseAppearance.DESTRUCTIVE if danger else Adw.ResponseAppearance.SUGGESTED)
        if extra:
            d.set_extra_child(extra)
        d.connect('response', lambda _, r: oui() if r == 'oui' else non() if non else None)
        d.present(self)

    def erreur(self, titre, texte):
        d = Adw.AlertDialog(heading=titre, body=str(texte))
        d.add_response('ok', 'OK')
        d.present(self)

    def attendre(self, texte):
        b = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=18, margin_top=36, margin_bottom=36, margin_start=36, margin_end=36)
        b.append(Adw.Spinner(width_request=48, height_request=48))
        b.append(Gtk.Label(label=texte, wrap=True, justify=Gtk.Justification.CENTER))
        d = Adw.Dialog(child=b, can_close=False)
        d.present(self)
        return d

    def bulle(self, texte, bouton=None, f=None):
        t = Adw.Toast(title=GLib.markup_escape_text(texte), timeout=6 if bouton else 4)
        if bouton:
            t.set_button_label(bouton)
            t.connect('button-clicked', lambda *_: f())
        self.bulles.add_toast(t)


class Launcher(Adw.Application):
    def __init__(self):
        super().__init__(application_id=catalogue.LAUNCHER, flags=Gio.ApplicationFlags.HANDLES_OPEN)

    def do_startup(self):
        Adw.Application.do_startup(self)
        GLib.set_application_name('Launcher macOS')
        shutil.rmtree(TRAVAIL, ignore_errors=True) # restes d'une installation interrompue
        c = Gtk.CssProvider()
        c.load_from_string(STYLE)
        Gtk.StyleContext.add_provider_for_display(Gdk.Display.get_default(), c, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)

    def do_activate(self):
        f = self.get_active_window() or Fenetre(self)
        f.present()
        return f

    def do_open(self, fichiers, n, indice):
        self.do_activate().installer(fichiers[0].get_path())


if __name__ == '__main__':
    sys.exit(Launcher().run(sys.argv))
