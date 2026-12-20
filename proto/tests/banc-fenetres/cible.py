# Fenêtre Linux où lâcher : écrit les types proposés, puis le contenu du premier type demandé en argument qui s'y trouve.
import gi, sys; gi.require_version('Gtk', '4.0')
from gi.repository import Gtk, Gdk, Gio, GLib
VOULUS = sys.argv[1:] or ['text/uri-list', 'image/png', 'text/html', 'text/plain;charset=utf-8']
def pose(t, drop, x, y):
    m = drop.get_formats().get_mime_types() or []
    print('lâché :', *m, flush=True)
    v = [k for k in VOULUS if k in m]
    if not v: return False
    def lu(d, r):
        try:
            f, k = d.read_finish(r); s = Gio.MemoryOutputStream.new_resizable()
        except GLib.Error as e: print('erreur', e.message, flush=True); d.finish(0); return
        def fini(s, r): # jamais de lecture bloquante ici : la demande ne partirait pas
            s.splice_finish(r); b = s.steal_as_bytes().get_data() or b''
            print(k, len(b), b[:300], flush=True); d.finish(Gdk.DragAction.COPY)
        s.splice_async(f, Gio.OutputStreamSpliceFlags.CLOSE_TARGET, 0, None, fini)
    drop.read_async(v[:1], 0, None, lu)
    return True
def active(app):
    w = Gtk.ApplicationWindow(application=app, title='cible'); l = Gtk.Label(label='cible'); w.set_child(l)
    t = Gtk.DropTargetAsync(actions=Gdk.DragAction.COPY, formats=Gdk.ContentFormats.new(VOULUS)); t.connect('drop', pose); l.add_controller(t); w.present()
a = Gtk.Application(application_id='org.essai.cible'); a.connect('activate', active); a.run([])
