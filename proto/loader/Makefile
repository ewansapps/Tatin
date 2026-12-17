CC      ?= gcc
CFLAGS  ?= -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
# Binaire statique et non PIE : toute sa section de code forme la zone
# « autorisée » du Syscall User Dispatch, et ses adresses restent basses.
LDFLAGS ?= -static -no-pie

SRCS = main.c dsc.c macho.c commpage.c trap.c bsd.c mach.c sysctl.c xlate.c mig.c sema.c sandbox.c attrlist.c threads.c workq.c kqueue.c ipc.c mktimer.c launchd.c ksyn/kern_synch.c ksyn/ksyn_shim.c windowserver.c creds.c services.c iokit.c fb.c accel.c nvrm.c oslog.c pont.c iosurface.c hid.c proc.c sha256.c eventlink.c net.c necp.c activite.c cles.c
OBJS = $(SRCS:.c=.o)

openmac: $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS)

%.o: %.c common.h kqueue.h ipc.h gen/xnu_names.h ksyn/ksyn_shim.h
	$(CC) $(CFLAGS) -fno-pie -c -o $@ $<

clean:
	rm -f openmac $(OBJS)

.PHONY: clean

# code d'Apple (kern_synch.c) : avertissements de style non corrigés
ksyn/kern_synch.o: CFLAGS += -Wno-parentheses -Wno-format -Wno-unused-variable -Wno-unused-but-set-variable -Wno-missing-field-initializers -Wno-implicit-fallthrough -Wno-unused-function
