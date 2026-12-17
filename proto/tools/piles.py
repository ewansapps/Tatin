import gdb, os
inf = gdb.selected_inferior()
for th in inf.threads():
    if os.environ.get('PILES_PRINCIPAL') and th.ptid[1] != inf.pid: continue  # fil principal seulement
    th.switch()
    f = gdb.newest_frame(); out=[]; n=0
    while f is not None and n < 40:
        if f.type() == gdb.SIGTRAMP_FRAME:
            o = f.older()
            if o:
                o.select()
                out.append(int(gdb.parse_and_eval("$pc")))
                fp = int(gdb.parse_and_eval("$rbp"))
                for _ in range(45):
                    if fp == 0: break
                    try:
                        ret = int(gdb.parse_and_eval("*(unsigned long*)%d" % (fp+8)))
                        fp = int(gdb.parse_and_eval("*(unsigned long*)%d" % fp))
                    except gdb.MemoryError: break
                    out.append(ret)
            break
        f = f.older(); n += 1
    if not out:  # thread qui exécute du code macOS : registres tels quels
        gdb.newest_frame().select()
        pc, fp = int(gdb.parse_and_eval("$pc")), int(gdb.parse_and_eval("$rbp"))
        if pc >> 32:
            out.append(pc & 0xffffffffffffffff)
            for _ in range(40):
                try:
                    ret = int(gdb.parse_and_eval("*(unsigned long*)%d" % (fp+8)))
                    fp = int(gdb.parse_and_eval("*(unsigned long*)%d" % fp))
                except gdb.error: break
                if not ret: break
                out.append(ret)
    print("THREAD", th.ptid[1], " ".join("0x%x" % a for a in out))
