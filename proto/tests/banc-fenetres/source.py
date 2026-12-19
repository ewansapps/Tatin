# Fenêtre Linux d'où glisser, un élément par ligne : source.py fichier 'fichier1|fichier2' texte=... png=image.png
import gi,sys; gi.require_version('Gtk','4.0')
from gi.repository import Gtk,Gdk,Gio,GLib
def active(app):
    w=Gtk.ApplicationWindow(application=app,title='source'); b=Gtk.Box(orientation=1); w.set_child(b)
    for a in sys.argv[1:]:
        l=Gtk.Label(label=a[-30:],hexpand=True,vexpand=True); s=Gtk.DragSource(actions=Gdk.DragAction.COPY)
        if a.startswith('texte='): c=Gdk.ContentProvider.new_for_value(a[6:])
        elif a.startswith('png='): c=Gdk.ContentProvider.new_for_bytes('image/png',GLib.Bytes.new(open(a[4:],'rb').read()))
        else: c=Gdk.ContentProvider.new_for_bytes('text/uri-list',GLib.Bytes.new(''.join(Gio.File.new_for_path(f).get_uri()+'\r\n' for f in a.split('|')).encode()))
        s.set_content(c)
        s.connect('drag-begin',lambda *x,a=a:print('debut',a,flush=True)); s.connect('drag-cancel',lambda s,d,r:print('annule',r,flush=True)); s.connect('drag-end',lambda s,d,m:print('fin',flush=True))
        l.add_controller(s); b.append(l)
    w.present()
a=Gtk.Application(application_id='org.essai.source'); a.connect('activate',active); a.run([])
