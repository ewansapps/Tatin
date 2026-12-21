# openmac : journal technique

Ce fichier est un journal : chaque partie décrit l’état du jour où elle a été écrite, et les premières sont dépassées.
Pour installer et utiliser openmac, voir le [README principal](../README.md).

Prototype de la **piste 2** : faire tourner le vrai `dyld` et le vrai dyld shared
cache d'Apple (macOS 26.7.2 x86_64, extrait du Hackintosh) sur Linux, sans
réimplémenter les bibliothèques d'Apple. Seul le **noyau** XNU est émulé.

## Principe

1. `openmac` (binaire Linux statique) prépare l'espace d'adressage comme le
   `execve()` de XNU :
   - mappe le dyld shared cache à son adresse d'origine (`0x7ff800000000`) et
     corrige ses pointeurs (« slide info » v2) ;
   - crée la zone « dynamic data » du cache (signature `dyld_data    v3`,
     identité et chemin du fichier de cache) ;
   - crée la commpage x86_64 (`0x7fffffe00000`) : capacités CPU, horloge TSC ;
   - charge l'exécutable et `/usr/lib/dyld`, puis construit la pile initiale
     (`argv`, `envp`, paramètres `apple[]`).
2. Il active le **Syscall User Dispatch** de Linux (≥ 5.11) : toute instruction
   `syscall` exécutée hors du code d'`openmac` lève un `SIGSYS`. Le code Apple
   est donc intercepté et ses appels sont émulés :
   - **BSD** (`bsd.c`, `sysctl.c`) : fichiers, mémoire, `sysctl`, `proc_info`,
     futex (`ulock`)… avec traduction des conventions (errno, drapeaux,
     `struct stat`, chemins) ;
   - **Mach** (`mach.c`, `sema.c`) : traps, mémoire virtuelle, sémaphores ;
   - **IPC Mach** (`ipc.c`) : vrais ports dans le processus — droits de
     réception et d'envoi, ensembles de ports, files de messages, `mach_msg`
     avec délai, messages complexes (droits de port, mémoire hors ligne),
     trailers (dont l'audit) ;
   - **messages MIG** (`mig.c`) : les ports « objets noyau » (tâche, hôte,
     threads, horloges, sémaphores) répondent à `host_info`,
     `host_get_clock_service`, `clock_get_time`, `task_info`,
     `task_get_special_port`, `semaphore_create`, au sous-système `mach_port_*`… ;
   - **fichiers et répertoires** (`attrlist.c`) : `getdirentries64`,
     `getattrlist`, `getattrlistbulk`, `statfs64` ;
   - **threads** (`threads.c`) : `bsdthread_create/terminate`, chaque thread
     macOS étant porté par un thread Linux avec son propre Syscall User
     Dispatch ; mutex et conditions passent par `ulock` (futex), réglage que le
     noyau annonce à libpthread ;
   - **workqueues** (`workq.c`) : pool de threads lancé à la demande de
     libdispatch (`workq_kernreturn`), relance des threads « garés » ;
   - **kqueue** (`kqueue.c`) : `kqueue`, `kevent`, `kevent64`, `kevent_qos` sur
     epoll (minuteries → timerfd, `EVFILT_USER` → eventfd, lecture/écriture),
     `EVFILT_MACHPORT` (avec réception directe du message), kqueue de la
     workqueue (un thread de surveillance remet les événements à libdispatch
     via des threads « kevent ») et **workloops** (`kevent_id`,
     `EVFILT_WORKLOOP`) : un seul thread sert un workloop à la fois, réveillé
     par une demande de thread ou un knote déclenché ;
   - **minuteries Mach** (`mktimer.c`) : `mk_timer_*` (ports qui reçoivent un
     message à l'échéance), sur des timerfd ; utilisées par CFRunLoop ;
   - **notifications Mach** (`ipc.c`) : « port mort », « envoi possible »,
     « plus d'émetteurs » ;
   - **launchd minimal** (`launchd.c`) : le port bootstrap reçoit les requêtes
     XPC de libxpc (dictionnaire sérialisé « @XPC »), les décode et les
     journalise (`-v 1`). Une recherche réussie renvoie `{req_pid,
     rec_execcnt, port}` (entiers non signés), avec le jeton d'audit de
     launchd (pid 1, root) : libxpc vérifie les deux. Services : le service
     de test `org.openmac.test`, `dirhelper`, `opendirectoryd.membership`,
     et le faux WindowServer si `OPENMAC_WINDOWSERVER=1` ; sinon « service
     introuvable » (erreur 113). Les connexions XPC (message
     d'enregistrement `w00t`) sont acceptées : le port remis par le client
     devient un port du service ;
   - **opendirectoryd** (`launchd.c`) : traduction uid/gid/nom ↔ UUID
     « de compatibilité » (comme Darling), d'après `/etc/passwd` et `/etc/group` ;
   - **dirhelper** (`services.c`) : crée `/var/folders/SS/NOM/{0,C,T}` et
     leurs sous-dossiers nommés (NOM : UUID + uid encodés en base 32 sans
     voyelles) ;
   - **identité** (`creds.c`) : uid/gid réels et effectifs émulés (`-U` :
     démarrer en root), modifiables par `set*id`, reportés dans les jetons
     d'audit ;
   - **faux WindowServer** (`windowserver.c`, expérimental) : journalise les
     messages de SkyLight ; répond au port de session (29010) ; la
     vérification de version (29000) bloque encore (voir `notes/`) ;
   - **psynch** (`psynch.c`) : attente noyau des mutex récursifs ou avec
     vérification d'erreur (les variables de condition associées restent à
     faire).
3. Le processus est isolé dans sa racine (`sandbox.c`) : espaces de noms
   utilisateur et de montage ; si le volume Système de macOS est disponible
   (copie locale `apple-binaries/system`, sinon volume monté), la
   racine de test lui est superposée (overlayfs : la racine de test d'abord,
   le volume en lecture seule dessous, les écritures dans un tmpfs jetable) ;
   montages de `/dev`, `/proc`, `/tmp`, de `/private/etc` du volume Données
   (copie `apple-binaries/system-data`, comptes utilisateurs), du cryptex et de la copie locale du
   cache dyld, puis `chroot`. Aucun privilège n'est nécessaire.
4. Il saute dans dyld, qui charge le programme avec le vrai libSystem du cache.

## Utilisation

```sh
cd proto/loader && make
./openmac [-v 0|1|2] -r ../../apple-binaries/rootfs /bin/ls -la /usr/bin
../tests/run-all.sh     # batterie de non-régression
```

- `-r` : dossier servant de racine `/` au programme macOS (chroot) ;
- `-x` : dossier du cryptex OS monté (défaut : `RACINE/../mnt/root`, ignoré
  s'il n'est pas monté) ;
- `-s` : volume Système de macOS à superposer (défaut : `RACINE/../system`,
  sinon premier `/mnt/macos/volN/root` contenant AppKit ; `-s -` pour aucun) ;
- `-U` : le programme démarre en root (identité émulée ; le processus Linux
  garde la tienne) ;
- `-C` : copie locale du dossier du cache dyld (défaut : `RACINE/../dyld-cache`
  s'il existe ; `-C -` pour lire le cache dans le cryptex) ;
- `-w` : répertoire de travail (chemin macOS) ;
- `-d` : dyld à utiliser (défaut `/usr/lib/dyld` ; `-D` pour le dyld du cache,
  qui ne démarre pas seul) ;
- `-v 1` liste les appels non gérés, `-v 2` trace tous les appels ;
- `-e VAR=VAL` ajoute une variable d'environnement.

En cas de plantage, la pile d'appels s'affiche ; `tools/sym.sh ADRESSE…` traduit
les adresses du cache en noms de fonctions. Si une bibliothèque Apple s'arrête
volontairement, son message `__crash_info` est affiché.

## État (5 décembre 2026)

Fonctionnent (`tests/run-all.sh`) : les programmes de test `hello`,
`threads` (4 threads, mutex, condition, join), `dispatch` (libdispatch : file
globale, groupe, sémaphore), `kq` (kqueue direct + `dispatch_after`),
`sources` (sources libdispatch : minuterie répétitive, lecture d'un tube),
`machmsg` (IPC Mach : messages simples et complexes, ensembles de ports,
1000 allers-retours entre threads) et `mainq` (source sur port Mach, file
principale et `dispatch_main()`) et `cfrunloop` (CoreFoundation : boucle
`CFRunLoop` avec minuterie, source manuelle, `CFMachPort` et file principale
de libdispatch), `psynch` (contention sur un mutex récursif) et `appkit`
(`[NSApplication sharedApplication]` avec la vraie AppKit, si le volume
Système est monté), `bootstrap` (recherche de services auprès de launchd),
`xpcpipe` (tuyau XPC dans le processus), et
les vrais outils Apple `/bin/echo`, `cat`, `date`, `ls`,
`pwd`, `/usr/bin/uname`, `sw_vers`, `env`, `id` (partiellement).

Services demandés par `NSApplication` au démarrage (aucun n'existe encore) :
`com.apple.system.notification_center` (notifyd), `opendirectoryd.libinfo`,
`logd`, `tccd.system`, `pasteboard.1`, `distributed_notifications`,
`windowserver.active`, `coreservices.launchservicesd`, `dock.server`.

Manque notamment : ces services, IOKit (`host_get_io_master`), les variables
de condition psynch, les filtres kqueue processus/signaux/vnodes, les signaux, `psynch` (verrous
lecteurs/rédacteurs), les sockets, les messages Mach entre processus, `launchd`/bootstrap, `fork`/`posix_spawn`. Puis, pour l'interface
graphique : WindowServer, IOSurface, Metal.

## Racine de test (`apple-binaries/rootfs`)

(Depuis le 16 décembre 2026, tout `apple-binaries` est créé par `installer.sh`.)

Contient des binaires Apple copiés du Hackintosh : **ne jamais publier ni
committer** (licence macOS). `System/Cryptexes/OS` est un dossier vide sur
lequel `openmac` monte l'image du cryptex (montée au préalable dans
`apple-binaries/mnt` : `apfs-fuse apple-binaries/cryptex-os/os.dmg apple-binaries/mnt`).
Le cache dyld en a été copié dans `apple-binaries/dyld-cache` (5,4 Go) : lu
à travers apfs-fuse, il ralentissait chaque lancement d'environ 11 s. Avec
cette copie, l'image du cryptex n'a plus besoin d'être montée : un tmpfs la
remplace.
`dev`, `proc` et `private/tmp` reçoivent les dossiers de l'hôte.

## Provenance

Formats et numéros tirés de sources ouvertes d'Apple (XNU, dyld : licence
APSL : kern_synch.c, pthread.c et pthread_asm.S de libpthread, fts.c de Libc)
et des en-têtes publics du SDK. `sdk/` contient nos propres déclarations minimales (pas le SDK d’Apple) et le
compilateur `cc-mac`. Aucun désassemblage de binaire Apple :
le diagnostic repose sur l'observation des appels système et sur la
symbolication des piles d'appels.

## Vrai WindowServer (en cours)

```sh
tools/windowserver.sh -v 1
```

(en root émulé, avec `-daemon` et ses services Mach déclarés d'avance dans
`OPENMAC_SERVICES`, comme launchd). Il passe l'abandon de privilèges, le bac
à sable, les dossiers par utilisateur, enregistre ses services
(`CARenderServer`, `backboard.hid-services.xpc`...), démarre son serveur de
rendu Core Animation, ouvre IOHIDSystem, lit les réglages HID, s'abonne aux
notifications de matériel, puis attend une carte graphique
(`AppleGPUWrangler`).

Ensuite (avec `AppleGPUWrangler`, `IOSurfaceRoot`, `IODisplayWrangler` et un
écran virtuel) : il ouvre l'écran, crée le curseur partagé, projette la
mémoire d'image, écrit sa configuration (`IOFBConfig`)... puis CoreDisplay
demande à Metal le GPU de l'écran (`MTLIOAccelCopyDeviceForRegistryID`) :
**sans GPU Metal, pas d'écran**. Metal charge le pilote d'un `IOAccelerator`
d'après ses propriétés `MetalPluginName` / `MetalPluginClassName` (module dans
`/System/Library/Extensions`).

**Écran virtuel** (`fb.c`) : imitation d'`IOFramebuffer` (IOGraphics, source
ouverte d'Apple, dans Darling) : un mode 1920x1080 32 bits, mémoire d'image
dans un memfd, curseur partagé (`StdFBShmem_t`, 5360 octets : taille et
champs mesurés en compilant les en-têtes d'Apple), les 21 méthodes du
client. Entrées mémoire (`mach_make_memory_entry`, `mach_vm_map` d'un objet :
alias par `mremap` des projections partagées).

**IOKit** (`iokit.c`) : port maître, registre (Root, IOResources,
IOHIDSystem), recherche par classe et nom (XML ou OSSerialize binaire),
propriétés sérialisées, itérateurs, connexions (`io_service_open_extended`,
`io_connect_method` journalisé, mémoire partagée), notifications (matériel
déjà présent seulement). Numéros des routines : `notes/iokit-mig-2800.txt`
(vérifiables avec `tools/mig-names.sh`, qui nomme les routines MIG d'une
trace grâce aux symboles des fonctions clientes).

Autres ajouts pour WindowServer : propriétés posées par les clients
(`set_properties`, relues ensuite), recherche par `IORegistryEntryID`, `bootstrap_check_in` et points d'écoute
XPC (le démon reçoit le droit de réception de ses services), domaine XPC du
processus, `work_interval_ctl`, `task_name_for_pid`, contexte des ports
gardés (`mach_port_guard`), un seul fil « gestionnaire » libdispatch à la
fois.

## GPU : pilote Metal NullMoth (en cours)

Le pilote NVIDIA de NullMoth (`ref/nvidia-macos-driver`, licence PolyForm
Noncommercial ; installé sur le Hackintosh) est un pilote Metal sur Vulkan :
`NVMTLDriver.bundle` (classe `NVMTLDevice`, sous-classe de `MTLIOAccelDevice`)
→ traducteur AIR → SPIR-V → NVK (Mesa) → NVRM.kext (le module noyau libre de
NVIDIA, branche 620, porté sous XNU). NVK y passe les commandes `NV_ESC_*` de
Linux par une couche mince (`nvrm_xnu`) : connexion IOKit = descripteur
`/dev/nvidiactl` (type 0) ou `/dev/nvidia0` (type 1), méthode 1 = ioctl,
projection = mmap. L'hôte Linux a le même module (620.85.02) : ces appels
pourront être transmis à `/dev/nvidia*`.

Déjà en place : la carte (`IOPCIDevice` 10de:1e84) et `NVAccel` (propriétés
`MetalPluginName` / `MetalPluginClassName`), `/Library/GPUBundles` copié du
volume Données, `csrctl` (SIP configuré comme le Hackintosh, 0x0A43). Metal
charge le pilote, qui ouvre `IOAccelDevice2` (type 5) et
`IOAccelSharedUserClient2` (type 6) : leurs méthodes (famille IOAccelerator
d'Apple, fermée) sont lues dans les données du kext extrait de la kernel
collection (`notes/ioaccel-methods.txt`), servies par `accel.c`
(`setup_dirty_ring` : zone partagée ; le reste à zéro pour l'instant).
L'initialisation de `MTLIOAccelDevice` passe, puis le pilote démarre NVK.

**Commandes NVRM transmises au pilote NVIDIA de l'hôte** (`nvrm.c`) : une
connexion NVRM (type `0x4E56000n`) ouvre le vrai `/dev/nvidiactl` (n = 0) ou
`/dev/nvidia0` (n = 1) ; la liaison (méthode 3) duplique ce descripteur sur le
numéro choisi par NVK (`dup2`), la commande (méthode 1) devient l'`ioctl`
Linux `_IOWR('F', numéro, taille)` (adresses valables telles quelles : même
espace mémoire), la projection un `mmap` de la longueur du `RM_MAP_MEMORY`
correspondant. Garde-fou : `OPENMAC_NVRM_LIMITE=N` (N premières commandes ;
-1 : toutes ; absente : aucune). Résultat : Metal voit « NVIDIA GeForce RTX
2070 SUPER (NVK TU104-A) » et le GPU exécute un remplissage de tampon.
Journal du pilote : `-e NVMTL_PROCESS_ENV=1` → `/tmp/nvmtl.log`.
Tests : `/opt/tests/metal` (liste des GPU Metal), `/opt/tests/metalfill`
(le GPU remplit un tampon, le processeur vérifie).

Avec le GPU, WindowServer crée son device Metal pour l'écran (le framebuffer
est relié à l'accélérateur par `IOAccelTypes` / `IOAccelIndex`, comme le
publierait IOAcceleratorFamily), puis ouvre `IOAccelSurface` (type 0) : prochain
chantier, les surfaces et le « display pipe » de la famille IOAccelerator.

### Chaîne d'affichage de WindowServer (en cours)

Ce que WindowServer (CoreDisplay, IOPresentment, GPUWrangler) attend, et ce
que fournit le registre émulé :

- **Moniteur** : `IODisplayConnect` → `AppleDisplay` sous le framebuffer, avec
  un EDID généré (1920x1080 à 60 Hz, « OpenMac ») ; sans IODisplay, l'écran est
  « hors ligne ». Méthode 5 du framebuffer : timing détaillé (148,5 MHz).
- **AppleGPUWrangler** (méthode 0xa0000002, 9148 octets) : en-tête de 60 octets
  (nombre de GPU), puis 16 blocs de 568 octets `{u16 id, u16, u32, u64 AGDC,
  u64 carte PCI, u64 nombre de framebuffers, [32] {u64 framebuffer, u64
  IOAccelIndex}, 3 x u64}` (encodage de type du framework + observation :
  `tests/gpuw.c`, `OPENMAC_GPUW_MOTIF`).
- **AGDC** (`NVDADeviceControl`, sélecteur = commande, d'après NullMoth) :
  1 fabricant, 0x980 capacités du GPU (identifiants de registre), 0x921
  configuration du lien (timing), 0x711 « plane scaler ».
- **IOPresentmentClient** sous l'accélérateur, **display pipe** (connexion de
  type 4 : `IOAccelDisplayPipeUserClient`, capacités `DisplayPipeSupported`,
  `TransactionsSupported`).
- Parcours du registre vers les parents (option 3), `io_connect_async_method`
  (traité de façon synchrone), propriétés en octets (2812).

- **IOSurface** : table des méthodes d'`IOSurfaceRootUserClient` extraite du
  kext (`notes/iosurface-methods.txt`) ; `get_limits` (13) : masques
  d'alignement, maxima, version (16 bits hauts = 1, sinon « framework versus
  kext version mismatch ») ; `s_log` (19).
- **Workloops** créés explicitement (`kqueue_workloop_ctl`, appel 530).
- **psynch** (mutex, variables de condition, verrous lecteurs-rédacteurs) :
  le synchroniseur du kext pthread d'Apple (`ksyn/kern_synch.c`, APSL) tourne
  dans le chargeur ; `ksyn/ksyn_shim.c` lui fournit les services du noyau
  (attente par futex et continuation, réveil ciblé, verrous, horloge,
  nettoyage différé). Test : `/opt/tests/psynch2`.

- **Branchement d'écran** : à l'inscription d'intérêt sur le framebuffer, le
  chargeur envoie `kIOMessageServiceIsSuspended` (0xe0000020, arguments
  `{regID, 1}`) au format XNU (`IOServiceMessageUserNotification`, références
  complétées à 64 octets, message porteur d'un droit d'envoi) ; CoreDisplay
  lit alors `wsch` et passe l'écran en ligne.
- **GPUWrangler** : commande 0x0c de 0xc0000001 = drapeaux du GPU (octet 6 :
  0x20 discret, 0x10 intégré, 0x02 amovible) ; fin de bloc : `+544`
  accélérateur, `+552` IOPresentmentClient.
- **Ports du registre** : un objet du registre garde le même nom de port
  (CoreDisplay indexe ses écrans par `io_service_t`).
- **Surfaces `IOAccelSurface`** (connexion de type 0 de l'accélérateur) :
  `SetIDMode`, `SetShape`, `SetShapeBacking[AndLength]`, verrous qui
  renvoient `IOAccelSurfaceInformation` (adresse, pas, taille, format) sur une
  mémoire partagée allouée par le chargeur. `OPENMAC_SURFACE_PPM=chemin`
  enregistre la surface en image après chaque écriture.
- **entitlements** : `csops` renvoie les blobs XML/DER de la signature de
  l'exécutable (le serveur HID de WindowServer les vérifie).

État (6 décembre 2026) : WindowServer met l'écran 1920x1080 en ligne
(« Display 0x68c00040 ... online »), choisit le mode de démarrage, envoie ses
transactions d'affichage et dessine le curseur flèche sur fond noir dans la
surface d'écran (rendu logiciel de QuartzCore). Prochaine étape : afficher
cette surface dans une fenêtre Wayland, puis connecter une application.

Voir l'écran de WindowServer dans une fenêtre Linux (SDL3, Wayland) :

    cc -O2 -o tools/ecran tools/ecran.c $(pkg-config --cflags --libs sdl3)
    tools/ecran /tmp/openmac-ecran &
    cd loader && OPENMAC_ECRAN=/tmp/openmac-ecran OPENMAC_NVRM_LIMITE=-1 ../tools/windowserver.sh

Le chargeur projette ce fichier avant le chroot et y copie la surface d'écran
(identifiant 1) à chaque déverrouillage en écriture ; la visionneuse se
rafraîchit quand le compteur d'images change.

### Plusieurs processus macOS : le pont Mach (`loader/pont.c`)

Chaque programme macOS tourne dans son propre processus openmac ; le pont
relie leurs messageries Mach :

- **Identité globale des ports** (pid d'origine, nom) ; recevoir un droit vers
  le port d'un autre processus crée un *port mandataire* : ce qu'on y envoie
  part vers le processus détenteur. Les droits de réception peuvent changer de
  processus (XPC), les messages sont alors relayés.
- **Transport** : sockets Unix abstraits `openmac/p/<pid>` (ils traversent le
  chroot) ; trames = message + table d'identités + mémoire hors ligne copiée ;
  jeton d'audit de l'expéditeur conservé (pid, uid).
- **Annuaire** : un service enregistré ou déclaré (`OPENMAC_SERVICES`) est
  publié sur `openmac/s/<nom>` ; `bootstrap_look_up` interroge les autres
  processus quand le service n'est pas local.
- **Mémoire partagée** : `shm_open` = fichier de `/dev/shm` ; une entrée
  mémoire Mach envoyée à un autre processus devient une projection partagée
  d'un fichier de `/dev/shm` (même adresse chez l'émetteur), projetée par
  `mach_vm_map` chez le récepteur.

Compléments (6 décembre, suite) :

- **Droits d'envoi entre processus** : un mandataire dont tous les droits
  reçus par le pont sont libérés le signale au propriétaire (trame
  « libération »), qui peut alors émettre « plus d'émetteurs » (barrières
  Core Animation) ; un droit de réception venu d'un autre processus compte un
  émetteur distant tant que ce processus vit ; mort d'un processus (fin de sa
  connexion) = ses ports mandataires deviennent des noms morts.
- `task_name_for_pid` d'un autre processus openmac : mandataire vers son port
  de tâche ; `mach_port_is_connection_for_service` (3240, XPC) accepté ;
  `mach_vm_region` (4816) d'après `/proc/self/maps` ; tableaux de ports hors
  ligne : disposition vue du récepteur (vérifiée par MIG).
- launchd : flux d'événements, `XPC_SERVICE_NAME` posé par `demon.sh`, agents
  (`LaunchAgents`, sans root) ; cfprefsd ne prend ici que le rôle d'agent,
  alias `com.apple.cfprefsd.daemon` -> `com.apple.cfprefsd.agent`.
- Display pipe : `request_notify` (asynchrone) mémorisé ; fin de transaction
  notifiée (11 arguments, bloc de fin en premier) seulement pour les
  transactions qui en ont un ; rendez-vous / réveil envoyés au port de
  notification du framebuffer ; VBL simulés (60 Hz) dans la mémoire du curseur.
- `tools/session.sh [-t s] programme` : notifyd, cfprefsd (agent),
  launchservicesd et WindowServer démarrés dans l'ordre (attente de la
  publication de chaque service), puis l'application ; journaux dans
  `$JOURNAUX`.

Compléments (6 décembre, fin) :

- **Ensembles de ports** : un port peut appartenir à plusieurs ensembles
  (jusqu'à 8), comme sous XNU ; `mach_port_insert_member` ajoute,
  `mach_port_move_member` retire de tous puis ajoute. CFRunLoop inscrit le
  port de réveil d'une boucle dans l'ensemble de chaque mode : avec un seul
  ensemble, le réveil du thread d'événements d'AppKit se perdait et
  `[NSApp run]` restait bloqué (`CGEventThreadStartPullingEvents`).
- **Pont** : une connexion fermée sans avoir transporté de trame est une
  sonde `pont_alive` ; y répondre par une sonde créait un ping-pong sans fin
  entre deux processus (des dizaines de milliers de connexions par seconde).
- **Compositeur logiciel** : `OPENMAC_SANS_ACCEL=1` cache l'accélérateur
  (classes `IOAccelerator`, `IOPresentmentClient`) ; WindowServer active alors
  « Software compositor » (`CompositorSW`) au lieu de la voie Metal. L'écran
  partagé recopie la mémoire d'image de l'IOFramebuffer (type 110) quand
  aucune surface d'écran accélérée n'existe.
- **Session de WindowServer** : elle est fixée par le premier processus root
  (euid 0) qui s'enregistre (« [checkin] Setting session securitySessionID »),
  normalement loginwindow ; sans elle, pas de processus de premier plan ni de
  rangement des fenêtres (« no LS session yet », « timed out fence »).
- `tools/session.sh` : démarre aussi `pboard` (presse-papiers, sinon l'appli
  plante dans `CFPasteboardCreate`) ; par défaut WindowServer sans
  accélérateur (`SANS_ACCEL=0` pour la voie Metal) et application en root
  (`APP_OPTS`, défaut `-U`) ; `WS_OPTS` pour WindowServer.
- `tools/piles.sh PID` : piles d'appels macOS symbolisées de tous les threads
  d'un processus openmac vivant (gdb + chaîne des pointeurs de cadre).

- **IOSurface** (`loader/iosurface.c`) : création (sélecteur 0, propriétés
  OSSerialize binaires, références d'objets comprises), recherche (4),
  libération (1), verrou/déverrou par le piège `iokit_user_client_trap`
  (piège Mach 100, index 2/3 ; la graine est dans la page partagée à +0xc).
  Résultat de 3176 octets décodé par observation (motif, voir l'en-tête du
  fichier) ; mémoire = `/dev/shm/openmac.iosurf.<id>` (page partagée puis
  pixels), retrouvable par un autre processus. Test `surface`.

État : **première fenêtre macOS affichée** (`captures/premiere-fenetre-2026-12-06.png`) :
`tests/fenetre.c` (NSWindow « Bonjour depuis macOS ») est composée par le vrai
WindowServer (compositeur logiciel) avec sa barre de titre, ses boutons et le
curseur. Pour la voir : `tools/ecran /tmp/openmac-ecran` puis
`OPENMAC_ECRAN=/tmp/openmac-ecran tools/session.sh -t 60 /opt/tests/fenetre`.
`session.sh` arrête tous ses processus en fin de session, sur interruption
(Ctrl+C, terminal fermé) et ceux d'une session précédente restés en vie : un
démon qui a appelé `dispatch_main()` n'a plus de thread principal (« exe
<defunct> », ligne de commande vide) et ses threads bloquent SIGTERM ; il est
retrouvé par son socket de pont (`ss -xl`, `@openmac/p/<pid>`) et tué par SIGKILL.

Démons d'Apple lancés d'après leur plist launchd : `tools/demon.sh
com.apple.notifyd` (le vrai notifyd : flux d'événements `PublishesEvents`
acceptés, abonnements vides). Session complète :

    tools/demon.sh com.apple.notifyd &
    OPENMAC_ECRAN=/tmp/openmac-ecran OPENMAC_NVRM_LIMITE=-1 tools/windowserver.sh &
    cd loader && ./openmac -r ../../apple-binaries/rootfs /opt/tests/fenetre

État : une application AppKit se connecte au vrai WindowServer (session,
version, mémoires partagées), `[NSApplication sharedApplication]` réussit et
`tests/fenetre.c` crée et « affiche » une NSWindow, mais WindowServer ne
redessine pas encore l'écran (pas de signaux de rafraîchissement VBL du
display pipe). Tests : `pont` (deux processus) dans `run-all.sh`.

Traces : `OPENMAC_TRACE=adresse,...` affiche les arguments et la valeur de
retour des fonctions données ; `OPENMAC_TRACE_DUMP=n` / `OPENMAC_TRACE_DUMPRET=n`
affichent n octets de l'objet en argument / renvoyé ; `OPENMAC_TRACE_PAS=n`
suit n instructions en pas à pas (registres seulement, aucune lecture du code).

Diagnostic : `OPENMAC_OSLOG=$(tools/oslog-addrs.sh)` affiche les messages
`os_log` des bibliothèques Apple (points d'arrêt sur `_os_log_impl` & co).

### Souris et clavier

`tools/ecran` écrit souris, molette et clavier dans le tube
`/tmp/openmac-entrees`. `loader/hid.c`, dans le processus de WindowServer, les
lit comme un pilote et les place (NXEvent) dans la file d'IOHIDSystem, lue par
le module `IOHIDNXEventRouter` d'Apple (détails : `notes/hid-entrees.txt`).
Vérifié avec `tools/simule.py` : déplacement de la fenêtre par sa barre de
titre, clics, touches et modificateurs reçus par l'application, fermeture par
le bouton rouge. Trace : `OPENMAC_HID_TRACE=1`. `tools/capture.py` : écran -> PNG.

### Fenêtre avec contenu (`tests/controles.c`)

Texte, bouton et champ de saisie fonctionnent (`captures/controles.png`).
Corrigé en chemin :

- Redimensionnement bloqué 1 s (« timed out fence ») : un droit d'envoi reçu
  d'un autre processus puis renvoyé dans un message n'était jamais rendu à son
  propriétaire (`proxy_sent_locked`, trame FRAME_RETAIN pour un tiers).
- Contenu périmé ou étiré après un nouveau dessin : chaque entrée mémoire reçue
  est désormais un objet neuf ; une zone déjà partagée garde son fichier.
- Port inscrit dans plus de 8 ensembles (64 maintenant) ; parcours des ports
  bornés par `end_index` et non plus par l'indice du prochain nom libre.
- Noms de ports avec génération, comme XNU ; mandataires inutilisés libérés.
- Un port de service rendu par le processus retourne à « launchd » et survit
  (WindowServer réserve `com.apple.iohideventsystem` deux fois).
- `-NSAutoFillHeuristicsEnabled NO` (session.sh) : sans l'assistant de Safari,
  AppKit relançait le remplissage automatique en boucle.
- Images déchirées : publication d'images stables, trois tampons (`accel.c`).

### Calculatrice d'Apple

`tools/session.sh -t 600 /System/Applications/Calculator.app/Contents/MacOS/Calculator`
fonctionne : calculs (souris, clavier), menus, mode scientifique, déplacement
(`captures/calculatrice*.png`). Il a fallu :

- masquer l'option `com.apple.security.app-sandbox` (macho.c ; pas de secinitd
  ni de Seatbelt ici). `OPENMAC_BAC_A_SABLE=1` la laisse visible ;
- `mach_vm_remap` sans copie = vrai alias mémoire (AttributeGraph / SwiftUI) ;
- `mach_port_extract_right` (fermeture des menus).

Reste : le panneau d'historique tourne sans fin, touches toutes grises (pas
d'orange), filet gris au bord haut et gauche de la fenêtre, pas d'ombres.

### TextEdit, français, AZERTY, enregistrement

`tools/session.sh -t 600 /System/Applications/TextEdit.app/Contents/MacOS/TextEdit` :
saisie, correcteur, panneau d'enregistrement, fichier RTF écrit sur le disque
(`captures/textedit-enregistrer.png`).

- Dossier personnel persistant : `apple-binaries/donnees/maison` = `/Users/mac`
  (passwd local modifié, originaux en `.origine`). Le reste des écritures,
  racine « Macintosh HD » comprise, est jeté en fin de session.
- `tests/clavier.c` choisit la disposition (French-PC), gardée par cfprefsd.
- `tools/lanceur.py` joue launchd : services XPC et démons à la demande
  (panneau Ouvrir/Enregistrer, ViewBridge, AppleSpell, filecoordinationd).
  `OPENMAC_XPC` décrit le service à xpc_main ; DiskArbitration est simulé
  (sessions sans disque) pour filecoordinationd.
- Noyau : attributs de volume, famille *at/xattr/flock, renommage entre
  montages, racine = fichier n° 2, /.vol, accessx_np, iopolicysys, sémaphores
  réécrits (destruction, plus de limite à 256), surfaces libérées (pièges
  4/5), SIGPIPE ignoré, `/proc/thread-self` (thread principal terminé).
- Outils : `tools/essai.sh` + `tools/evenements.py` (scénarios), os_log
  décode les CFString, `tools/xpcessai.sh`.

### Types de fichiers et réouverture (7 décembre 2026)

Le vrai `lsd` tourne (lancé par `session.sh`, base gardée dans
`apple-binaries/donnees/lsd`). TextEdit enregistre, réenregistre et rouvre ses
documents, par la ligne de commande ou par Fichier > Ouvrir
(`captures/textedit-ouvrir.png`). Il a fallu :
- les drapeaux BSD des fichiers (`chflags`), gardés dans `user.openmac.flags` ;
- `getattrlist` : ACL et code d'erreur omis quand il n'y en a pas, comme XNU ;
- `security.mac.sandbox.sentinel` et de vrais jetons `sandbox_extension` ;
- `pthread_setname_np` (proc_info 5/2) ;
- des numéros de fichiers uniques, identiques entre processus (overlay
  `xino=on` + marque par système de fichiers), et une table numéro -> chemin
  commune (`/dev/shm/openmac.fichiers.UID`) vérifiée à chaque recherche.

Attention : `OPENMAC_TRACE` n'est pas sûr dans un programme à plusieurs threads
(il a fait planter `lsd`) ; `TRACE_APP` ne trace que l'application, `TRACE_SVC`
les services lancés à la demande.

Reste : le panneau ne voit pas un fichier créé depuis son ouverture précédente
dans la même session (pas de FSEvents) ; barre latérale presque vide ; dates
absentes de l'aperçu ; icône vide dans les alertes (pas d'iconservicesagent).

- `tests/injecteur.c` (CGEventPost) n'est plus utilisé : WindowServer refuse
  les événements synthétiques d'un programme que tccd n'autorise pas. Le vrai
  tccd tourne dans la session (base dans `apple-binaries/donnees/TCC`).
- Ajouts en chemin : `guarded_open_np`/`guarded_close_np`/`guarded_pwrite_np`,
  `open_dprotected_np`, `mkdirat`, verrous `fcntl` (dont OFD, SQLite),
  `proc_info` pour les autres processus openmac (fiche
  `/dev/shm/openmac.proc.<pid>`), `proc_info_extended_id`,
  `getattrlist(ATTR_CMN_FULLPATH)` (realpath), un seul volume vu de macOS
  (même numéro de périphérique partout ; pas de volumes `/System/Volumes/*`,
  sinon CarbonCore s'arrête : « volume … already exists »), piège Mach 11
  (mémoire purgeable), `OPENMAC_LIER=hôte:chemin_macOS` (dossiers persistants).

### Banc d'essai de 16 applications Apple (7 décembre 2026, sans correction)

`tools/banc.sh DOSSIER APP...` ; planche : `captures/banc-2026-12-07.png`
(démarrage, puis clic sur le menu Pomme ; les fonctions ne sont pas testées).

- Fenêtre affichée, menu actif : Automator, Livre des polices (liste vide),
  Grapher, Éditeur de script, Aide-mémoire, Terminal (pas de pseudo-terminal).
- Menu actif, pas de fenêtre : Aperçu, QuickTime Player.
- Échecs : WindowServer plante (IOSurfaceClientGetIndexedTimestamp, surface nulle).
- Dictionnaire : Bus error à l'initialisation de JavaScriptCore (remappage mémoire).
- Horloge : assertion UIKitMacHelper (application Catalyst).
- Colorimètre : « Unexpected __ulock_wait error » (libdispatch).
- Raccourcis : assertion `platformBinary` (csops).
- Moniteur d'activité : /usr/lib/libLaunchServicesSupport.dylib introuvable.
- Notes : pas de base CoreData. Réglages Système : quitte aussitôt (code 0).
- Non lancées : Hex Fiend, CotEditor (copiées dans /Users/mac/Applications).

### Échecs, Terminal, Dictionnaire, Hex Fiend (7 décembre 2026, soir)

Banc relancé : `captures/banc-2026-12-07-apres.png`.

- **Processus Unix** (`loader/proc.c`) : fork, execve (le chargeur se relance
  avec `-K`, déjà dans la racine ; scripts `#!`), posix_spawn, wait4, signaux
  (cadre XNU, sigreturn, sigsuspend, SA_RESTART), select, termios,
  pseudo-terminaux (`/dev/ttysNNN` = `/dev/pts/N`), contrôle des tâches.
  `/usr/bin/login` est remplacé par `/bin/zsh` (pas de PAM ni d'opendirectoryd).
  `kill` ne vise que des processus openmac. `OPENMAC_ENFANTS_V` : journal des
  programmes lancés. Reste : `tty` répond « not a tty », `top` s'arrête aussitôt.
- **WebKit** : `mach_vm_map` sans objet = mémoire neuve (une case libre était
  prise pour l'entrée 0) ; `apple-binaries/cryptex` = copie de `os.dmg` sans le
  cache dyld (apfs-fuse + rsync), montée en lecture seule.
- **IOSurface** : +16 du résultat = horodatages indexés (WindowServer plantait).
- **DiskArbitration** simulé aussi pour les applications (Hex Fiend).
- Échecs : fenêtre ouverte, échiquier blanc : SceneKit veut Metal, fermé aux
  applications (`OPENMAC_NVRM_LIMITE`). À n'ouvrir qu'avec l'accord de l'utilisateur.
- Échouent encore : Horloge, Notes, Réglages Système, Raccourcis, Moniteur
  d'activité, Colorimètre.

### Bureau : Dock et plusieurs applications (7 décembre 2026, nuit)

`tools/bureau.sh [-t s] [applications…]` : écran, Dock, applications
(`captures/bureau.png`). `tools/lancer.sh NOM` ajoute une application à la
session ; `tools/session.sh bureau` lance le Dock seul (job launchd, avant les
applications, sinon leurs fenêtres disparaissent). Il a fallu :
- csops répond pour le processus demandé (entitlements publiés dans
  `/dev/shm/openmac.ent*`), CS_PLATFORM_BINARY pour les programmes du système ;
- AMFI 102 (contraintes de lancement) ; `com.apple.dock.server` introuvable pour
  le Dock lui-même tant qu'il ne l'a pas pris (supposition, évite 60 s d'attente) ;
- workloops : propriétaire (filt_wlupdate, filt_wlprocess de XNU) ;
- verrous avec délai (fcntl 10 et 93) pour trustd ;
- `hw.cputype` : toute valeur « hw.*cpu* » était écrasée par le nombre de cœurs ;
- à la demande (lanceur.py) : trustd, iconservices, sharedfilelistd.

Reste : cliquer une icône du Dock ne lance rien (runningboardd, CoreServicesUIAgent) ;
applications ouvertes absentes du Dock ; pas de fond d'écran, de Finder ni
d'horloge ; petits défauts d'affichage sur la Calculatrice. Colorimètre : ne
plante plus, rien à l'écran. Notes : « ne peut pas accéder à ses données ».
GPU pour les applications : étape suivante, PRÉVENIR avant (travail enregistré).

### Carte graphique : Metal dans les fenêtres (7 décembre 2026, nuit)

`GPU=1` (Metal pour les applications) ou `GPU=2` (WindowServer compose aussi
l'écran avec la carte) devant `tools/bureau.sh`, `session.sh`, `lancer.sh`.
Test : `tests/metalfen.c` (compilé par `tests/construire.sh`). Captures :
`premiere-fenetre-metal`, `bureau-gpu-echecs`. Points clés :
- IOSurface 34 / 35 (surface <-> port Mach) : entrée mémoire nommée
  `openmac.iosurf.<id>`. Sans elles, toute image CAMetalLayer ou OpenGL arrivait vide.
- IOPresentment : CoreDisplay cherche « NVDA » dans la classe du framebuffer
  (`GetSystemGPUVendors`) -> `NVRMNVDAFramebuffer`, nom du kext NullMoth.
- Display pipe : transaction_end (+16 identifiant, +24 plans, +32 IOSurface, +256
  contexte du rappel, à usage unique). Réponse, 11 mots : [0] contexte, [1]
  identifiant, [3] date, [8] événement (1 = effectuée) ; après le retour de
  l'appel, par un thread à 60 Hz.
- L'échappement 0xe2 (mémoire vidéo partagée) est refusé : NullMoth recopie
  chaque image en mémoire système. Cache de shaders : `donnees/gpu`.
- Requêtes noyau venues d'un autre processus (`t_distant`) : jamais d'écriture à
  ses adresses.
- Échecs (Intel) = OpenGL, pas Metal : OpenGL logiciel d'Apple. Plateau affiché,
  pièces absentes. Les services cvms (compilateurs) ont été essayés puis retirés :
  l'agent x86_64 plante dans le module CPU d'OpenCL (libcl2module.dylib cherchée
  et absente) et le Dock n'apparaissait plus avec eux.

### Lancer depuis le Dock (7 décembre 2026, fin de soirée)

Un clic dans le Dock (ou `open`) passe par LaunchServices -> `runningboardd` (vrai
démon, à la demande) -> launchd (`loader/launchd.c`) -> `tools/lanceur.py` ->
`tools/lancer.sh`. `OUVRIR=1 tools/lancer.sh NOM` passe par `/usr/bin/open` ;
`bureau.sh` l'utilise, et les applications apparaissent dans le Dock.
- launchd : 1000 création de tâche (réponse `job-handle`, `job-state` NON signé :
  1 = en marche, 3 = terminée ; `pid`), 1001 surveillance (port de réception sous
  la clé `monitor`), fin annoncée dessus (`wait4-status`, `os-reason-*` exigés),
  1003 suppression, 1008 tâche par pid.
- Pont : mort d'un processus revérifiée pendant 2 s (sinon fenêtres fantômes).
- `mach_vm_copy` (MIG 4807) manquait : icônes des applications dans le Dock et
  pièces d'Échecs en dépendaient.
- getattrlist (volume) : SPACEUSED après SPACEAVAIL ; attributs 19 à 22 après quota,
  réserve et ATTRIBUTES.
- `distnoted` lancé à la demande (notifications entre applications).
- Diagnostic : `OPENMAC_PONT_DUMP=xpc` (messages XPC en clair), pile macOS à chaque
  abort, `OPENMAC_OBJ_BRUT=1`. Lire sa propre mémoire par gettid(), pas getpid()
  (échoue quand le thread principal est parti).
- Arrêt : Ctrl+C ou fermeture de la fenêtre (bureau.sh, session.sh).
- État au clic : TextEdit, Calculatrice, Calendrier, Contacts s'ouvrent ; Notes :
  « ne peut pas accéder à ses données » ; Rappels plante (dispatch_sync sur sa
  propre file) ; Plans : assertion, sans fenêtre ; Réglages et Apps : rien.

### Finder (8 décembre 2026)

`tools/bureau.sh` lance aussi le vrai Finder. Marchent : fenêtres (icônes, liste),
barre latérale (Ctrl+Cmd+S), icônes et noms français, nouveau dossier, renommer,
corbeille, double-clic sur un document, clic dans le Dock. Points clés :
- `__ulock_wait` (verrou) : renvoyer s'il reste VRAIMENT d'autres attentes.
- `coreservicesd` à la demande : identifiant de volume commun à tous (sinon le
  Finder se réenregistrait sans fin). Il exige `/dev/fsevents` (émulé, muet) et
  les jetons d'identité (MIG 3457 / 3458).
- Icônes de dossiers vides : `CI_ENABLE_CL_CPU=0` pour iconservicesagent
  (CoreImage sans OpenCL processeur ; cvmsServ transmet une source nulle).
- `appleeventsd` + messages en file transmis avec un droit de réception cédé
  (pont) : ordre « ouvrir ce document ».
- Chemins `/.nofollow/…` et `/.resolve/N/…` de macOS 26.
- Diagnostic : `OPENMAC_OSLOG_TOUT=<adresse de _os_log_type_enabled>` (messages de
  débogage), `tests/fichechemin.c`, `tests/ctrlc.py`.
- Absents : Récents et recherche (Spotlight), mise à jour automatique des dossiers
  (fseventsd), iCloud, AirDrop.
- Carte graphique : depuis 18 h 41, RM_ALLOC 0xc46f refusé (0x1e, adresse USERD
  0x7fff007fc000) pendant que l’utilisateur faisait tourner des modèles d’IA sur la carte ;
  remarche après redémarrage (confirmé le soir même).

### Fond d'écran (8 décembre 2026)

Le Dock demande le fond à `WallpaperAgent` (service `com.apple.wallpaper`). Points clés :
- `workq_kernreturn(0x30)` (REQTHREADS2) : fils « coopératifs », base des tâches async de
  Swift. Non géré jusque-là : ces tâches ne démarraient jamais, dans toutes les applications.
- IOSurface à plans (HEIC, vidéo) : `tests/surfaceplans.c` ; compteurs d'utilisation dans la
  page partagée (+0x18, +0x1c) : `tests/surfaceusage.c` (sinon tampons écrasés).
- Services `extensionkitservice` et `coremedia.videodecoder` (HEVC logiciel d'Apple : marche).
- Appels BSD 341 / 342 (stat étendu), 353 (getauid). `/usr/bin/sips` installé pour les essais ;
  il échoue à renommer son fichier (code 13) et sort le HEIC noir (à voir).
- L'extension « aerials » ne se lance pas : requête launchd 0x3ef (submitExtension) non gérée.
  L'agent affiche alors son image de secours, DefaultAerial.heic ; session.sh lui présente à ce
  nom le JPEG d'Apple ou l'image de `FOND=` (surface 4:4:4 blanche en rendu logiciel ; GPU non essayé).
- 0x3ef servirait aussi à Réglages Système (panneaux = extensions) : bonne piste suivante.
- Toujours en panne : Notes (données), Rappels (dispatch_sync), Plans et Réglages (sans fenêtre).
  Barre de menus vide tant qu'aucune application n'est active.

### Horloge et Centre de contrôle (8 décembre 2026)

`session.sh bureau` lance `com.apple.controlcenter` (horloge, Wi-Fi, Centre de contrôle). Points clés :
- `containermanagerd` (dossiers de groupe) : débloque aussi Notes et Rappels. Il exige la
  signature de ses clients : csops CDHASH / IDENTITY / TEAMID (`loader/sha256.c`, `macho.c`),
  proc_info 30 (plateforme), `kern.bootsessionuuid`, fcntl 63 / 64.
- Minuteurs à heure murale (dispatch_walltime : NOTE_ABSOLUTE | NSECONDS | MACH_CONTINUOUS_TIME) :
  lus en temps Mach, ils n'arrivaient jamais (`tests/minuteurmural.c`).
- `OPENMAC_PAS_DEVANT=1` : premier SetFrontProcessWithInfo (30577) refusé pour l'agent du fond
  d'écran et le Centre de contrôle, sinon aucune application ne s'active au démarrage.
- Date : `com.apple.menuextra.clock` ShowDate=1. Wi-Fi grisé : pas de `airportd`.
- Un clic sur les icônes de droite n'ouvre encore rien. Plans et Réglages : toujours sans fenêtre.

## Réglages Système (9-11 décembre 2026)
- L'application démarre, affiche ses menus en français et trouve tous ses panneaux. WindowServer annonçait « session non ouverte » (pas de loginwindow) : le chargeur corrige ce champ (`session_ouverte`, message 29116).
- Ses panneaux sont des **extensions** (`.appex`). launchd sait désormais les soumettre (0x3ef), les lancer (0x3ee) et décrire leurs propriétés à runningboardd (0x2c8 : `process-type` et `service-type` en non signé, `XPCServiceEndpoints`, `instance`, `XPCExtensionHostPID`).
- Débloqué le 11 décembre : runningboardd ne lisait pas les adresses parce que launchd (0x2c8) annonçait un « démon ». Il faut `service-type` = 5 (service XPC ; 1-2 démon, 3 ange, 4 application) et `XPCServiceEndpoints` en **tableau** de `{XPCServiceEndpointName, XPCServiceEndpointPort (droit d'envoi)}` ; runningboardd les remet alors dans la réponse de lancement (`managedEndpointByLaunchIdentifier`). Extensions actives par défaut (`EXTENSIONS=0` pour les couper). Panneaux vérifiés : Général, Fond d'écran, Moniteurs. L'extension Aerials (fonds animés) plante (CacheDelete), sans effet visible.
- Variables de débogage : `OPENMAC_PT`, `OPENMAC_ST` (types envoyés à runningboardd), `TRACE_RB`/`TRACE_DUMP` (traces dans runningboardd), `TOUT_SVC`/`TOUT_NOM` (journaux de débogage d'un service).

## GarageBand (en cours, 9 décembre 2026)
- Copié depuis le Hackintosh via une clé USB (apfs-fuse bloque sur les gros fichiers compressés) : l'application dans `donnees/maison/Applications`, ses sons dans `rootfs/Library`.
- **Avec `GPU=2`** : interface complète, création d'un projet et d'une piste d'instrument, bibliothèque de sons, saisie musicale. Sans carte graphique : « Initialisation des graphismes impossible » ; avec `GPU=1` : WindowServer (rendu logiciel) se bloque en se connectant à lui-même.
- Son, ce qui marche : coreaudiod (session console `IOConsoleUsers`, `IOPMrootDomain`, `thread_policy_get`, `thread_info`, `host_statistics(64)`, `mlock`), le serveur MIDI, le registre des Audio Units, les services de pilotes « Core-Audio-Driver-Service » (un processus par exemplaire, `_MultipleInstances`). Le pilote Bluetooth est caché à coreaudiod (`OPENMAC_CACHER`).
- Notre pilote `son/OpenMacAudio.c` (AudioServerPlugIn, `son/construire.sh`) : sortie stéréo 48 kHz choisie par défaut ; il écrit dans le tube `/tmp/openmac-son`, joué par `pw-cat` (session.sh ; `SON=0` pour couper).
- **Le son sort** (9 décembre 2026, soir) : la lecture vers le pilote passe par les **EventLink** (`loader/eventlink.c` : `mach_eventlink_create` MIG 716200, appels BSD 496 signal / 497 attente / 498 signal+attente ; compteur sur 56 bits, code d'erreur dans l'octet haut ; état partagé dans `/dev/shm/openmac.evl.*`, futex entre processus, transporté par le pont). Le pilote reçoit l'opération « WriteMix » (`'rite'`). Test : `tests/eventlink.c`.
- Outils : `OPENMAC_ABSENTS=motif` (fichiers cherchés mais absents), `OPENMAC_CACHER=nom,…` (fichiers invisibles), `PILES_PRINCIPAL=1` / `PILES_DELAI` (tools/piles.sh).

## Lancer les applications (10 décembre 2026)
- `/Applications` existe (dans `rootfs`) : GarageBand, CotEditor et Hex Fiend y sont rangés ; le Finder y ajoute de lui-même les applications d'Apple.
- Le Dock a une pile « Applications » affichée en grille (comme un Launchpad) : un clic sur une icône lance l'application.
- `tools/lancer.sh Nom` cherche aussi dans `/Applications`. Pour ajouter une application : copier son `.app` dans `apple-binaries/rootfs/Applications`.
- « Apps » (le remplaçant du Launchpad dans macOS 26) et Spotlight demandent le moteur d'indexation de Spotlight : pas encore.

## Son sans crépitement (10 décembre 2026)
- Le son produit par macOS était parfait (vérifié sur un « la » pur joué par `afplay` : aucune rupture). Le crépitement venait de `pw-cat` lisant directement le tube : il manquait de son ou bloquait selon l'arrivée des paquets du pilote.
- `tools/son.py` : réserve tampon d'environ 32 ms entre le tube et `pw-cat` (silence si le son manque, une image retirée ou doublée pour la dérive d'horloge). `SON_VOLUME=0..1`, `SON_TRACE=1` (statistiques dans son.log).
- `afplay` et les AudioQueue marchent : `mach_make_memory_entry_64` avec `MAP_MEM_NAMED_CREATE` crée une mémoire partagée neuve ; `mach_memory_entry_ownership` (4902) accepté.
- `tools/lancer.sh /usr/bin/outil …` : les outils en ligne de commande ne reçoivent plus les options des applications graphiques.

## Résolution de l'écran (10 décembre 2026)
- `RESOLUTION=2560x1440 tools/bureau.sh` : taille de l'écran macOS, retenue dans `apple-binaries/donnees/resolution` (`RESOLUTION=defaut` : 1920x1080). Fonctionne en mode logiciel et avec `GPU=2`.
- Le chargeur lit `OPENMAC_RESOLUTION` (fb.c, `ecran_mode()`) : timings CEA pour 1920x1080, CVT à blancs réduits sinon ; EDID du moniteur virtuel généré à la volée ; mêmes valeurs pour IOFramebuffer, AGDC/IOPresentment (GPU=2) et les bornes du pointeur (hid.c).
- Visionneuse : F11 bascule le plein écran. Fichier d'écran partagé agrandi (trois images d'avance jusqu'en 2560x1440).
- Pas encore : changer de résolution pendant la session (Réglages Système > Moniteurs).

## Volume et nouveau pont audio (10 décembre 2026, soir)
- Pilote `son/OpenMacAudio.c` : contrôles « Volume » (niveau, -64..0 dB, gain = curseur²) et « Silence » sur la sortie ; gain appliqué avec rampe par paquet. Valeurs gardées dans le stockage du pilote (`Plug-In.org.openmac.audio` dans `com.apple.audio.SystemSettings.plist`). Le curseur « Son » du Centre de contrôle marche. `OPENMAC_SON_TRACE=1` : propriétés demandées au pilote.
- `/Library/Preferences/Audio` est persistant : `apple-binaries/donnees/audio` (OPENMAC_LIER dans session.sh).
- `tools/son.c` (compilé par session.sh) remplace `son.py` + `pw-cat` : client PipeWire, le son est fourni depuis le fil temps réel de PipeWire, réserve de 30 ms (`SON_RESERVE`), dérive corrigée image par image, coupures notées dans `son.log`. `SON_CIBLE` (sortie), `SON_COPIE` (copie de ce qui est joué). `son.py` reste en secours si la compilation échoue.
- Mesures : le « la » d'afplay et une gamme jouée dans GarageBand arrivent sans rupture jusque dans PipeWire (enregistrés sur une sortie virtuelle muette). Crépitement signalé par l'utilisateur non reproduit : à revérifier avec `son.log`.
- `tests/volume.c` (`/opt/tests/volume [valeur]`) : lit et règle le volume de la sortie par défaut (session complète nécessaire).

## Changer de résolution depuis Réglages Système (11 décembre 2026)
- fb.c : la résolution de démarrage (`RESOLUTION` / `OPENMAC_RESOLUTION`) est la plus grande ; s'y ajoutent les tailles standard plus petites (jusqu'à 1024x768). `setDisplayMode` (sélecteur 4) change de mode en direct, en logiciel comme avec `GPU=2` ; la visionneuse suit la taille.
- Le mode choisi est noté dans `/Library/Preferences/org.openmac.ecran` ; au démarrage suivant il passe en tête de liste et devient le timing préféré de l'EDID (WindowServer prend celui-là ; la résolution native devient le 2e descripteur). Les plus grandes résolutions sont alors sous « Afficher toutes les résolutions ».
- `/Library/Preferences` entier est persistant : `apple-binaries/donnees/preferences` (l'ancien `donnees/audio` y est devenu `Audio`).

## « Crépitement » de GarageBand : c’était le métronome (12 décembre 2026)
- Signalé seulement pendant la lecture, jamais en jouant au clavier. Enregistrement de la sortie du pilote : un toc de ~10 ms toutes les 24 000 images exactement (120 à la noire), plus fort un temps sur quatre, tous identiques à 0,0001 près. Métronome coupé : silence total pendant 11 s (tête de lecture après la fin de la région).
- Confirmé à l’oreille par l’utilisateur le 12 décembre : métronome coupé, les notes sont lues sans bruit parasite. Problème clos.
- Attention aux essais : GarageBand rouvre le dernier projet de l'utilisateur, et l'enregistre automatiquement.

## Mémoire vive (12 décembre 2026)
- Bureau + GarageBand (`GPU=2`) : +18,6 Go avant, +1,6 Go après sur l'écran d'accueil ; +2,2 Go avec un projet ouvert et du piano. Mesuré sur « utilisé » de `free`, fenêtre de visualisation non comprise.
- Cause principale : `dsc.c` recalait les pointeurs du cache dyld dans chaque processus (environ 360 Mo de pages privées, × 41 processus). Les zones recalées sont maintenant enregistrées une fois (`apple-binaries/dyld-cache/.recale1-*`, 487 Mo sur le disque, recréées si le cache change) et projetées : pages partagées, copiées seulement si elles sont modifiées. Démarrage d'un processus : 0,06 s au lieu de 0,3 s. `OPENMAC_SANS_RECALE=1` : ancienne méthode.
- Pages géantes coupées (`PR_SET_THP_DISABLE`) : 32 Mo par processus (zone nano de malloc). `OPENMAC_THP=1` pour les garder.
- `/dev/shm/openmac.*` (environ 300 Mo) supprimé en fin de session.
- `tools/memoire.py [n]` : mémoire réelle (PSS) par processus et par catégorie. Les démons passés par dispatch_main() n'ont plus de thread principal : il faut lire `/proc/<pid>/task/<tid>/smaps`. `pgrep -x openmac` ne trouve rien (le nom est « exe »).
- Reste le plus gros : WindowServer, environ 900 Mo.

## GarageBand : enregistrement, export, sons (12 décembre 2026)
- Enregistrement d'une piste MIDI au clavier et export (Partage > Exporter le morceau vers le disque) vérifiés en AAC et WAV ; fichiers lus par ffmpeg. Le métronome activé se retrouve dans l'export : le couper avant.
- `tools/sons-garageband.py` : paquets de sons téléchargés depuis Linux sur audiocontentdownload.apple.com, d'après la liste de GarageBand (garageband10412.plist) ; détection par `FileCheck`, écriture limitée à Library/Application Support/{GarageBand,Logic} et Library/Audio. Groupes essentiels et instruments installés ; restent batteries (5,0 Go) et ios (0,6 Go). Bureau fermé obligatoire.
- Les sons encore grisés de la bibliothèque ne sont dans aucun de ces groupes : paquets séparés (707 au total, 42,7 Go, partagés avec Logic), installables par leur nom exact.
- `OPENMAC_DOSSIER_MAISON=dossier` : autre dossier personnel macOS, pour les essais sans toucher aux vrais documents.

## Accès à Internet (12 décembre 2026)
- `loader/net.c` : sockets BSD (IPv4, IPv6, locales) traduites vers celles de Linux, options, messages avec descripteurs, poll, liste des cartes (sysctl PF_ROUTE, SIOCGIF*). Carte de la route par défaut = `en0`. Les sockets locales sont des adresses abstraites « om<chemin> » (chaque processus a sa propre racine).
- `loader/necp.c` : NECP (501, 502), par où Network.framework demande si une destination est joignable ; suit les changements de réseau (rtnetlink). Pas de VPN, filtres ni agents côté macOS : c'est Linux qui décide des routes.
- `loader/kqueue.c` : EVFILT_SOCK (connexion établie, fermée, en erreur), EV_CLEAR sur les descripteurs, knotes retirés à la fermeture du descripteur.
- Noms de sites : `tools/resolveur.py` (Linux, à la place de mDNSResponder, protocole dnssd_ipc.h) pour getaddrinfo ; `reseau/dnssd.c` (programme macOS, `reseau/construire.sh`, installé dans rootfs/Library/OpenMac) pour `com.apple.dnssd.service` (NSURLSession). `DNS_TRACE=1` : questions notées dans resolveur.log. Pas de Bonjour (.local).
- `securityd` d'Apple lancé à la demande (trousseau, base MDS dans `donnees/mds`) : nécessaire à l'ancienne pile TLS. A demandé pid_for_task, umask et getppid = 1.
- Vérifié : curl et nscurl en HTTP et HTTPS (TLS 1.3), CFStream (`tests/fluxhttps.c`), certificats expiré / mauvais nom / auto-signé refusés, 80 Mo identiques en local ; Météo reçoit ses données (réponse 200).
- Pas encore : fenêtre de Météo et Bourse (applications de type iPad : scènes FrontBoard) ; Dictionnaire > Wikipédia joint le serveur mais affiche « Aucune entrée trouvée » (cause inconnue) ; configd, proxys ; navigateur (WebKit est dans le cryptex, Safari.app absent) ; App Store et iCloud non essayés.
- `RESEAU=0` : pas de résolution de noms (les connexions par adresse restent possibles). Test local : `tests/reseau.sh`.

## Navigateur web (12 décembre 2026)

`navigateur/` : petit navigateur (Objective-C, AppKit + WKWebView) posé sur le WebKit d'Apple, Safari étant absent de
notre copie de macOS. `navigateur/construire.sh` le compile et l'installe dans `/Applications/Navigateur.app`.
Onglets, barre d'adresse et de recherche (DuckDuckGo), recherche dans la page, zoom, téléchargements, vidéos H.264.

Ce que WebKit a demandé au chargeur :
- `lanceur.py` : services `com.apple.WebKit.{GPU,Networking,WebContent…}` à exemplaires multiples, lus dans le cryptex ;
- `bsd.c` : mémoire anonyme jamais réservée d'avance (JavaScript prend 64 Go d'adresses d'un coup) ;
- `ipc.c` : droit « une fois » de l'avis « plus d'émetteurs » rendu d'office ; l'avis « nom mort » apporte une référence ;
- `sema.c` : un sémaphore Mach envoyé à un autre processus devient un compteur partagé (/dev/shm, futex) ;
- `mig.c` : une entrée mémoire survit à la libération de la zone d'origine ; `thread_info` 5 et 10 ;
  `thread_set_exception_ports` accepté sans effet.

Vidéos par morceaux (MediaSource : YouTube…) : H.264, VP9, AAC et Opus lus ; AV1 non proposé par WebKit ici. Il a fallu :
- `lanceur.py` : `audiomxd` à la demande (`com.apple.coremedia.routingcontext.xpc`…), sans quoi
  `AVSampleBufferAudioRenderer` ne se crée pas et toute piste audio est refusée ;
- `launchd.c` : port muet pour `com.apple.BluetoothServices` (sinon audiomxd le redemande en boucle) ;
- `sysctl.c` : `kern.osvariant_status` d'un Mac ordinaire (à 0, coreaudiod s'arrêtait à la fin d'un son).

Reste : le service de pilote audio (Core-Audio-Driver-Service) plante quand le dernier son s'arrête (variante
EventLink démarrée, arrêt de la variante sémaphore) ; coreaudiod le relance au son suivant. Réglage
Event_Link_OoP_IO non trouvé (FeatureFlags et FEATUREFLAGS_DISABLED sans effet).

Limites connues : WebKit signale aussi l'absence de WebPrivacy et de la
navigation sécurisée (listes de sites dangereux) : **aucune protection contre l'hameçonnage**. Les processus
des pages ne sont pas isolés par un bac à sable comme sur un vrai Mac.

### Minuteurs en avance, plantages gardés (12 décembre 2026, soir)

- Changer la qualité d'une vidéo YouTube bloquait la lecture. Cause : `timerfd` suit CLOCK_MONOTONIC, le temps Mach
  l'horloge brute (30 µs d'écart par seconde ici) ; un minuteur sonnait un peu trop tôt et CoreFoundation/WebKit
  l'oubliait. `mktimer.c` et `kqueue.c` attendent maintenant le reste. Concerne toutes les applications.
- Navigateur : menu Présentation > Plein écran (Ctrl+Cmd+F).
- `donnees/plantages/<date>/` : journaux des programmes plantés, copiés au démarrage de la session suivante (10 gardées).
- `distnoted` système lancé à la demande ; une extension morte deux fois de suite au lancement n'est plus relancée.
- Plantage du navigateur au passage en plein écran (vu une fois par l'utilisateur) : non reproduit en 200 bascules.

## Applications Mac Catalyst : Météo et Bourse (13 décembre 2026)

Météo et Bourse sont des applications iPad adaptées au Mac (UIKit, plateforme macCatalyst). Il a fallu :
- `lanceur.py` : l'agent `UIKitSystem` (com.apple.uikitsystemapp : `com.apple.frontboard.systemappservices`…),
  qui fournit écrans et scènes à UIKit, et le service `com.apple.geod` (recherche de lieux, cartes) ;
- `lancer.sh` : une application Catalyst passe par `open` (runningboardd doit la lancer comme application, sinon
  UIKitSystem refuse la scène : « Client is not a UIKit application ») ;
- `sysctl.c` : `hw.product` (CloudKit lève une exception sans lui ; Bourse s'arrêtait) ;
- `bsd.c` : renommer un dossier entre deux montages Linux (EXDEV) le copie puis supprime la source (geod).

Fonctionne : recherche de ville, météo heure par heure et sur 10 jours, animations ; cours, graphiques, actualités.
Reste : la carte des précipitations (« Not able to take a snapshot without valid metal device »), et le fond animé
de Météo trop petit (dimensions d'écran « de secours » : bande en bas de la fenêtre).

## Lien écran ↔ carte graphique, carte de Météo (13 décembre 2026)

- `ipc.c` / `iokit.c` : un objet du registre IOKit qui passe d'un processus à l'autre (pont) reprend, chez le
  récepteur, le nom de port local de ce nœud (type de référence 0x800), comme XNU qui réunit les droits vers un
  même ipc_kobject. SkyLight (`SLSDisplayCopyCurrentMetalDevice`) compare le port de l'accélérateur de l'écran,
  reçu de WindowServer, au `acceleratorPort` du MTLDevice : sans cela, VectorKit (MapKit) choisissait OpenGL
  puis un périphérique nul (« Not able to take a snapshot without valid metal device »).
- `bsd.c` : `fstat64_extended` (343), `fcntl` F_SINGLE_WRITER (76) et F_PREALLOCATE (42) : copyfile en a besoin
  (geod ne pouvait pas recopier ses ressources de base, d'où « Incorrect SHA1 »).
- `oslog.c` : `OPENMAC_TRACE_PILE=n` affiche r8, r9 et n arguments de pile ; `session.sh` : `WS_TRACE` trace
  WindowServer.

Météo : la carte des précipitations s'affiche (radar, repère de la ville). Reste : le fond de carte est un
quadrillage, les styles (`default-*.styl`, ressources « opportunistes » filtrées par échelle) ne sont jamais
téléchargés par geod (la tâche opportuniste rend nil, aucun scénario actif) ; nuages du ciel animé dessinés en
carrés opaques (défaut antérieur, indépendant de ce lien).

## Plans (13 décembre 2026)

- `sysctl.c` : `hw.target` (CoreLocation `headingAvailable` faisait CFRelease(NULL) : Plans s'arrêtait au démarrage).
- Plans s'ouvre (barre des menus, panneau latéral, commandes). Fond de carte : quadrillage, comme Météo.
  Enquête : geod ne télécharge que les ressources sans filtre ; les 2 190 ressources filtrées par échelle
  (styles `.styl`, icônes…) sont écartées car `-[GEOResourceFiltersManager activeScales]` rend un ensemble vide
  (`activateScale:` est vide sur macOS ; il lit la config `ActivateAllResourceFilters`, que la préférence
  `com.apple.GEO` ne change pas). URL de base des ressources : https://gspe21-ssl.ls.apple.com/ (chemin exact inconnu).

## Fond de carte (Plans, Météo) — 13 décembre 2026

`-[GEOResourceFiltersManager activateScale:]` ne fait rien sur macOS et `activeScales` dépend de la configuration
GeoServices `ActivateAllResourceFilters`, lue dans la base de geod (`~/Library/Caches/com.apple.geod/Vault/
GEOConfigStore.db`, table `defaults`), pas dans les préférences `com.apple.GEO`. Sans elle, geod ne télécharge
que les ressources sans filtre et aucun style (`*.styl`) : fond de carte en quadrillage. `session.sh` y inscrit
désormais `ActivateAllResourceFilters = 1` (base créée si absente). Environ 150 ressources (~55 Mo) sont
téléchargées au premier usage, assez vite pour que la carte s'affiche dès la première ouverture.

## Nuages de Météo, compilateur Metal — 14 décembre 2026

Les nuages animés de Météo (`Mica/*.caml`, particules `CAEmitterLayer`) sont des HEIC avec alpha. CMPhoto les
décode dans une IOSurface BGRA à alpha **non prémultiplié** et l'indique dans les pièces jointes groupées de la
surface (mode alpha « StraightAlpha », octet 100). Core Animation lit ces pièces jointes avec
`IOSurfaceGetBulkAttachments`, directement dans la page partagée de la surface (132 octets à +0x34), pour décider
s'il doit prémultiplier (`fc_has_premultiply` de ses shaders). Notre IOSurface acceptait `s_set_bulk_attachments`
sans rien garder : l'image passait pour prémultipliée et chaque particule devenait un carré blanc.
`s_set_bulk_attachments` (27) écrit maintenant dans la page partagée (donc visible des autres processus, dont
WindowServer), `s_get_bulk_attachments` (28) la relit ; pièges 8 (retrait des valeurs « pont CoreVideo ») et 9
(retrait des pièces jointes, masque complet seulement) traités. Test : `tests/surfacebulk.c`.

Plans : `com.apple.MTLCompilerService` (compilation Metal depuis le source) est lancé à la demande ; sans lui,
« Metal library creation failed ». Zoom testé jusqu'à l'échelle des bâtiments sur Paris et Lyon.

Restent : `s_query_transaction_list` (61) refusée (message « IOSurfaceQueryTransactionList got non-success »,
sans effet visible connu)  ; la bande sous le ciel de Météo (plus visible depuis la correction des nuages, constat de l’utilisateur le 15 décembre ; lien non vérifié).

### Extension Aerials (14 décembre 2026, soir)

L'extension de fond d'écran Aerials s'arrêtait au démarrage du bureau : CacheDelete faisait `statfs`
sur `/System/Volumes/Data`, que nous refusions (un seul volume, « / »), puis insérait nil dans un tableau.
`statfs` répond maintenant pour ce chemin avec le volume « / ». Reste un message sans effet : pas d'UUID
FSEvents pour le volume (« Unable to make CacheDeleteVolume … FSEventsUUID »).

## Revue des applications (15 décembre 2026)

Outil : `tools/revue.py secondes App...` (dans une session déjà lancée : ouvre, capture, note les plantages, ferme).
Non lancées : Assistant migration, Assistant Boot Camp. « S'ouvre » = fenêtre correcte, fonctions non essayées.

Défaut général corrigé : `pont.c` gardait 64 correspondants au plus par processus sans jamais rendre les places des
processus terminés ; après 7 à 10 applications ouvertes, notifyd ne pouvait plus répondre et `open` restait bloqué.
Places rendues (`menage_locked`), limite 1024 ; 24 ouvertures d'affilée vérifiées.

Plantent ou se ferment : (Mail : réparé le 16 décembre, voir plus bas) Livres
(`com.apple.ibooks.BLService` absent, puis objet libéré), Podcasts (JavaScriptCore : « invalid thread » err 4, sans
doute thread_get_state), Dictaphone (CoreData 134060), Téléphone (accès aux contacts refusé par TCC juste avant),
Mots de passe (plantage dans notre chargeur), (Moniteur d'activité : réparé le 16 décembre, voir plus bas),
Configuration audio et MIDI (MobileDevice.framework absent), Capture d'écran (service XPC introuvable),
Informations système, Image Playground (s'arrêtent sans message).
S'ouvrent avec un défaut : Musique et TV
(« Une erreur inconnue s'est produite »), App Store et Jeux (« Connexion impossible »), Astuces (contenu
indisponible), FaceTime, Siri et Échange de fichiers Bluetooth (aucune fenêtre), Utilitaire de disque (chargement
sans fin après 28 s), Contacts (fenêtre vide), Mission Control (reste affiché quand on ouvre une application).
« Apps » et Time Machine se ferment aussitôt : non jugées (la première passe la main au Dock).
Livres et Podcasts, sans bac à sable, écrivent leurs bases dans ~/Documents.

## Mode fenêtres : chaque fenêtre macOS est une fenêtre Wayland (15 décembre 2026)

    tools/app.sh TextEdit GarageBand     # une ou plusieurs applications
    tools/app.sh --arret                 # fermer la session macOS invisible

La première application démarre la session macOS (bureau compris) en arrière-plan ; les suivantes la réutilisent. Elle s'arrête 60 s (`REPOS=`) après la dernière application. Pas en même temps que `tools/bureau.sh`.

- `fenetres/module.c` : bibliothèque macOS chargée dans chaque application (`DYLD_INSERT_LIBRARIES`, posé par `tools/lanceur.py` si `FENETRES=1`). L'application décrit et capture **ses propres** fenêtres : capturer celles des autres est refusé par TCC, que l'on ne contourne pas.
- `fenetres/partage.h` : format du dossier partagé (`$XDG_RUNTIME_DIR/openmac-fenetres`, vu comme `/opt/openmac/partage`).
- `fenetres/pont.c` -> `tools/fenetres` : client Wayland. Fenêtre = `xdg_toplevel` (titre, `app_id` = `openmac-<identifiant macOS>`, comme le fichier .desktop, tailles limites) ; menus et bulles = `xdg_popup`, feuilles = sous-surface (popup si elles dépassent de la fenêtre). La barre des menus est découpée dans l'écran de WindowServer et posée en haut de la fenêtre (molette pour la faire défiler si la fenêtre est étroite).
- Attribution de la barre : elle change avant que l'application ne se dise devant, et une application qui démarre se croit parfois devant à tort ; on attend donc qu'une seule se dise devant et 0,9 s de calme.
- Ctrl gauche = Commande (sauf dans Terminal), Ctrl droit = Contrôle ; `CTRL=control` pour désactiver. Fermer la dernière fenêtre quitte l'application (`GARDER=1` pour l'éviter). `BAVARD=1` : journal détaillé dans `$XDG_RUNTIME_DIR/openmac-fenetres.log.pont`.
- Vérifié dans un Hyprland imbriqué : souris, clavier, menus, copier-coller entre applications macOS, feuille d'enregistrement, redimensionnement, déplacement par la barre de titre, GarageBand (projet, piste, menus), vidéo 60 i/s affichée à environ 40 i/s.
- Pas fait : glisser-déposer avec Linux, copie de fichiers, échelle autre que 1. Non vérifiés : plein écran, réduction. Une fenêtre ne peut pas dépasser l'écran macOS, qui suit maintenant celui de Linux (voir « Écran macOS à la taille de celui de Linux »).

Corrigé au passage : `open(NULL)` faisait planter le chargeur (TextEdit, Mots de passe) ; il rend maintenant EFAULT.

Corrigé le 16 décembre : WindowServer mourait d'une erreur de bus au bout de quelques minutes (fenêtre figée, puis toute application refusait de s'ouvrir). `/dev/shm` se remplissait (16 Go) : `loader/iosurface.c` n'effaçait que les fichiers des 255 premières surfaces d'un processus (créateur déduit du numéro ; il est maintenant noté). Aussi : surfaces d'un programme mort effacées après 10 à 20 s, création refusée si `/dev/shm` est plein, journaux de niveau 1 limités (1 message sur 1000 après 3000 ; `VERBOSITE=2` pour tout), et si WindowServer s'arrête, `tools/session.sh` ferme la session et `tools/app.sh` prévient par une notification.

Aperçu réparé (16 décembre) : ses tuiles demandent une IOSurface dont la largeur est un nombre à virgule (OSNumber « 63 bits » = double, « 31 bits » = float), lu comme un entier donc refusé ; corrigé dans `oss_num` (`loader/iosurface.c`). Vérifié : PNG, transparence, JPEG de 24 Mpx, PDF, zoom, rotation, annotations, enregistrement, « Créer à partir du presse-papiers » avec une image copiée sous Linux. Aussi :
- application à documents lancée sans rien ouvrir : le module déclenche son « Ouvrir… » au bout de 3,5 s sans fenêtre (`proposer_ouverture`, `fenetres/module.c`) ;
- application rouverte pendant qu'elle quitte : la demande était perdue, `tools/app.sh` la refait ;
- `fenetres/construire.sh` n'était pas exécutable (`app.sh` l'appelle quand une source change).

### « Ouvrir avec » : fichiers de Linux dans les applications macOS (16 décembre 2026)

`tools/app.sh --fichiers App fichiers...` ; c'est aussi la commande des entrées de menu (`%F`). Réglage : page « Ouvrir avec » du Launcher.
- Le dossier personnel de Linux est visible dans macOS sous `/Users/mac/Linux` (`lier_linux`, `loader/sandbox.c` ; entrée « ~dossier:chemin » d'`OPENMAC_LIER`). Ses éléments cachés sont recouverts au démarrage de chaque programme ; ce n'est pas une barrière contre un programme hostile. `OPENMAC_DOSSIER_LINUX=` (vide) : ne rien montrer ; le banc d'essai met un dossier à lui.
- Fichier placé ailleurs (NAS, clé, dossier caché) : copié dans les Téléchargements de macOS (`tools/fichiers.py`), avec notification.
- Types : `launcher/types_fichiers.py` (Info.plist + types de CoreTypes -> MIME). `proteger_defauts` écrit dans `mimeapps.list` l'application qui était celle du double-clic, car nos entrées passeraient avant ; sauvegarde du premier état : `~/.config/mimeapps.list.avant-openmac`. Une application qui dit tout ouvrir n'est déclarée que pour les textes.
- Chargeur : noms accentués équivalents (é composé ou décomposé, `chemin_equivalent` dans `xlate.c`) ; `chmod` et `setattrlist` (droits, date de modification) réels sous `/Users`, sinon un fichier privé enregistré par macOS devenait lisible par tous.
- Limite : sans carte graphique (`GPU=0`), Aperçu affiche les vignettes mais pas l'image.
- Banc d'essai : la session imbriquée se reconnaît à ce qu'elle n'existait pas avant, jamais à sa date (l'horloge recule au démarrage ; un écran virtuel avait été ajouté au vrai bureau).

À surveiller : plantage du service Core-Audio-Driver-Service (`donnees/plantages`, `19-02-12`, `19-14-48`, même adresse), sans effet visible, cause inconnue.

### Presse-papiers et menu d'applications

- **Presse-papiers** (dans les deux sens) : texte, HTML, RTF, PNG (le TIFF de macOS est converti), 64 Mio au plus. Quand une fenêtre macOS reçoit le clavier, le pont lit la sélection Wayland et l'application la dépose dans NSPasteboard avec le type `org.openmac.linux` (pour ne pas la renvoyer). Dans l'autre sens, l'application de devant surveille `changeCount` (150 ms) ; le pont ignore un numéro déjà vu. Seulement en mode fenêtres. Du HTML seul se colle en texte brut dans TextEdit.
- **Menu** : les applications y sont ajoutées ou retirées une à une depuis le Launcher (ci-dessous) ; le choix est dans `~/.local/share/applications/openmac-<identifiant>.desktop`. Les applications non choisies y ont aussi une entrée, cachée (`NoDisplay=true`) : c'est par elle (`StartupWMClass` = `app_id` de la fenêtre) que le dock de GNOME trouve leur nom et leur icône, sinon un engrenage. `tools/app.sh` complète ces entrées à chaque démarrage de macOS (`tools/menu.py --fiches`), avant l'ouverture des fenêtres ; celles d'applications disparues sont retirées. Vérifié sous Ubuntu 24.04 (GNOME 46) le 19 décembre 2026. `tools/menu.py` installe le Launcher et actualise les entrées (à relancer si le projet change de dossier) ; `--retirer` enlève les applications. Hors terminal, `tools/app.sh` prévient par notification.

### Launcher (`launcher/launcher.py`, GTK 4 + libadwaita)

- Démarrer ou arrêter macOS, ouvrir le bureau complet, lancer une application (point vert : ouverte), rechercher, installer, désinstaller (corbeille), choisir le menu de Linux. Le menu ☰ montre aussi les applications qui ne marchent pas encore (liste `DEFAUTS` de `catalogue.py`, à tenir à jour avec la revue).
- `installation.py` : .dmg (7z), .pkg (xar, cpio, pbzx), .zip/.tar (bsdtar), dossier .app par glisser-déposer. Copie dans `/Applications` (rootfs). Refuse : Apple Silicon seulement, macOS trop récent demandé, image chiffrée, paquet sans application. Les scripts d'installation des .pkg ne sont pas exécutés. Vérifié avec Rectangle (dmg = pkg = zip), MacVim, Hex Fiend, MacDown.
- `session.py` : état lu dans `$XDG_RUNTIME_DIR/openmac-fenetres.pid` (`.pret` : prêt, contient le délai d'arrêt ; `.fin` : arrêt en cours) et dans `<pid>.app`. `tools/app.sh --demarrer` : macOS seul, sans arrêt automatique.
- Essais : `tests/banc-fenetres/banc.sh` (Hyprland imbriqué caché, souris et clavier virtuels) et `isole.sh` (seconde session macOS en bac à sable, pendant que l'utilisateur se sert de la sienne).

### Moniteur d'activité (16 décembre 2026)

- `loader/activite.c` : mesures lues dans `/proc` (programmes, processeurs, mémoire, disques, cartes réseau) pour `proc_info` (listpids, rusage, variantes 2, 4, 18, 19, 20), `host_processor_info`, `processor_set_statistics`, `vm_statistics64`, `task_info` (20, 22, 23, 26), `kern.procargs2`, `vm.swapusage`. Le vrai `sysmond` d'Apple (`tools/lanceur.py`) fait le reste.
- La liste ne montre que les programmes macOS ; les totaux sont ceux du PC. Un démon passé par `dispatch_main()` n'a plus de fil principal : sa mémoire se lit dans `/proc/<pid>/task/<autre fil>`.
- « Libre » = vraie mémoire libre pour les outils de `/usr`, mémoire disponible pour les applications (contrôle de GarageBand).
- Disques : un seul `IOBlockStorageDriver` dans `iokit.c`, total des disques physiques. Réseau : compteurs des vraies cartes dans `NET_RT_IFLIST(2)`.
- Énergie : « Applications ces 12 dernières heures » attend sans fin `systemstats` (qui s'arrête : « Unable to initialize telemetry_module ») ; `session.sh` choisit « toutes les opérations » au premier lancement.
- À zéro ou vides : ports, réseau par programme (ntstat), GPU, mémoire partagée/privée et « Fichiers et ports ouverts » de la fiche, « Opération parente ». « Échantillonner » non vérifié.
- `kqueue.c` : les workloops inutilisés sont libérés (`wl_libere`) ; avant, chaque file de libdispatch gardait un descripteur jusqu'à la fin du programme (toutes applications).
- Mode fenêtres : le Dock, sur l'écran invisible, prenait les clics donnés en bas des grandes fenêtres. `session.sh` le masque par ses préférences (`autohide`, délai énorme), réglages d'origine gardés sous `openmac-avant` et rendus par le bureau complet. Les options sur la ligne de commande du Dock sont ignorées. Pour voir l'écran invisible : `tools/capture.py /tmp/openmac-ecran sortie.png`.

### Mail, comptes et trousseau (16 décembre 2026)

- Services ajoutés à `tools/lanceur.py` : `AccountsUISupportService`, `MailMigratorService`, `MailServiceAgent`, `maild`, `accountsd`, `secd`. `accountsd` et `secd` tournent au nom de l'utilisateur (sans `-U`, liste `UTILISATEUR`) : en root, `accountsd` viserait le trousseau du système, absent.
- `loader/bsd.c` : `proc_dirtycontrol` (proc_info 8), sans lequel `accountsd` s'arrête ; csops 6 (`CS_OPS_PIDOFFSET`), sans lequel `securityd` refuse tout client (« UNIX[Invalid argument] »).
- `tools/trousseau.sh` (lancé par session.sh) : crée puis déverrouille `login.keychain`. Mot de passe au hasard dans `apple-binaries/donnees/trousseau.cle` (0600), donné à `security -i` par l'entrée standard. `ProtectLoginKeychainWithDP` est désactivé dans `/Library/Preferences/FeatureFlags/Domain/Security.plist` : sinon macOS veut lier le trousseau à la puce de sécurité.
- `loader/cles.c` : AppleKeyStore en logiciel, visible de `secd` seulement ; clés emballées en AES-256 (RFC 3394, vecteur 4.6 vérifié) avec `~/Library/Keychains/openmac-materiel.cle`. Perdre ce fichier ou `trousseau.cle` = ressaisir les mots de passe. Protection : celle des fichiers de l'utilisateur, pas celle d'une puce.
- Vérifié avec `tests/courrier/courrier.py` (IMAP + SMTP en mémoire) et `dns.py`, dans un espace réseau isolé : ajout du compte, réception, HTML, envoi, réponse, suppression, redémarrage de session. Un certificat non reconnu est refusé. `OPENMAC_OSLOG=$(tools/oslog-addrs.sh)` montre les messages internes (Mail, accountsd, secd).
- Non vérifié : un vrai fournisseur, la connexion Google/Microsoft/iCloud (page web), les pièces jointes. Ne marche pas : accepter à la main un certificat non reconnu. Nom proposé par défaut : « System Administrator » (les applications tournent en root).

## Installation et publication (16 décembre 2026)
- `installer.sh` (racine du projet) recrée tout depuis un macOS monté : copie (`system`, `dyld-cache`, `cryptex`, `system-data`), compte « mac » au numéro de l'utilisateur, racine `rootfs`, compilation, pilote NullMoth (`--pilote-gpu`), tests, Launcher.
- `proto/sdk` remplace le SDK de Darling : nos déclarations minimales et `cc-mac`. Comparé à l'ancien : mêmes tailles, positions et constantes.
- Essayé dans un dossier vierge avec les seuls fichiers publiables : sans pilote (Calculatrice, TextEdit, Navigateur) et avec le pilote public 3.4.1 (Échecs en Metal). Non essayé : copie directe depuis une partition montée, modèle `/private/etc` de `Templates/Data`, autre distribution qu'Arch, autre version de macOS.
- `GPU` vaut 2 si la carte NVIDIA et le pilote sont là, 0 sinon (`tools/app.sh`, `launcher/session.py`).
- **`installer.sh --telecharger`** (17 décembre 2026) : `scripts/telecharger-macos.py`, en Python seul, lit InstallAssistant.pkg à distance (xar > UDIF > HFS+ > zip) et n'en prend que 9,7 Go sur 18,4.
  - Volume Système : `payload.NNN` (pbzx, Apple Archive). `links.txt` donne les fichiers identiques stockés une seule fois (`=` source, `+` copies) ; `fixup.manifest` la liste complète, qui sert de contrôle final.
  - Cryptex (RIDIFF10) : le contrôle contient la taille de l'image, les emplacements de ses fichiers compressés, puis par fichier : taille réelle, taille compressée, 1, premier emplacement, nombre d'emplacements, genre (14 = LZBITMAP), et 12 octets par bloc de 64 Ko. Les données sont ces fichiers décompressés, puis les octets restants de l'image, où se lit l'arborescence APFS. Volume scellé : numéros de nœuds relatifs à la racine, étendues dans un arbre à part.
  - Comparé à la copie locale : 451 028 éléments du Système, 9 fichiers du cache dyld et 7 624 éléments du cryptex identiques (contenu, droits, liens). Arrêt brutal, Ctrl-C, morceau abîmé, absence d'Internet et `--refaire` essayés ; Calculatrice, TextEdit et Navigateur ouverts depuis cette copie, sans pilote NVIDIA.
  - Le modèle `/private/etc` de `Templates/Data` est donc essayé aussi.

## Écran macOS à la taille de celui de Linux (17 décembre 2026)
- Défaut : sur une installation neuve, une bande vide restait sous les grandes fenêtres. Une fenêtre macOS ne peut pas dépasser l'écran macOS invisible, qui valait 1920x1080 par défaut. Sans rapport avec le pilote NVIDIA.
- `tools/fenetres --ecran` donne la plus grande largeur et la plus grande hauteur des écrans de Linux, en pixels logiques (xdg-output, sinon `wl_output`). `app.sh` la transmet au démarrage de macOS (`OPENMAC_RESOLUTION` et `OPENMAC_RESOLUTION_IMPOSEE`, qui ignore la taille retenue pour le bureau complet). `RESOLUTION=LxH` l'impose.
- Entre 3744 et 3832 pixels de large, macOS passe de lui-même en Retina (échelle 2), quelles que soient la hauteur et la taille physique annoncée. `module.c` demande alors le même mode à l'échelle 1 pour la session (`echelle_un`, fonctions publiques CGDisplay).
- Essayé dans Hyprland : 1920x1200, 2560x1440, 2560x1600 à l'échelle 1,25 et 3840x2160, avec et sans carte selon les cas. Limites : 3840x2160 au plus ; un écran branché après le démarrage de macOS n'est pris en compte qu'au suivant.

## Français et anglais (17 décembre 2026)
- Installateur, Launcher, menu et notifications : français si le système est en français, anglais sinon ; `OPENMAC_LANGUE=fr|en` l'impose. Chaque message porte ses deux versions : `T('français', 'English')` (`launcher/langue.py`, `tools/langue.sh`). Pour en ajouter un, écrire les deux.
- Options en anglais en plus des françaises : `--download`, `--check`, `--redo`… (`installer.sh --help`), `app.sh --start`, `--stop`, `--files`, `menu.py --remove`.
- Entrées de menu : `Name` en anglais et `Name[fr]`. Restent en français : commentaires et tests.

## Langue et clavier de macOS (17 décembre 2026)
- `tools/langue.sh` (`langue_mac`) traduit la langue de Linux pour macOS : `MAC_LANGUES` (langue des messages), `MAC_LOCALE` (région des formats, d'après `LC_TIME`), `MAC_LANG` (programmes Unix). `session.sh` les fixe pour toute la session ; avant, le français était écrit en dur. Sans traduction dans la langue demandée, une application s'affiche en anglais.
- `tools/clavier.py` pose la disposition de Linux (lue par `tools/fenetres --clavier`) dans `com.apple.HIToolbox.plist`. Sans elle, une installation neuve avait le clavier français d'Apple pour tout le monde. Une disposition choisie dans macOS est respectée ; un changement sous Linux est suivi au démarrage suivant de macOS. Disposition inconnue : américaine.
- Essayé : anglais avec `us`, allemand avec `de`, français avec `fr`. Les autres dispositions viennent de la table, sans avoir été essayées.

## Nom (17 décembre 2026)
- Le projet s'appelle maintenant Tatin (avant : Open-macOS, puis OpenMac). Le chargeur, les chemins et les identifiants internes gardent `openmac`.

## Rapport pour les signalements (17 décembre 2026)
- `installer.sh --rapport` (`tools/rapport.py`) écrit `tatin-report.txt` : système, vérifications, tests, fin de la session et plantages. Les journaux peuvent contenir des noms de fichiers ou du texte : seules les lignes de plantage d'openmac, qui ne contiennent que des adresses, en sont extraites (expressions `PLANTAGE` et `SUITE`). Pour retrouver les fonctions : `tools/sym.sh`, les adresses sont les mêmes avec le même macOS.
- Formulaires GitHub : `.github/ISSUE_TEMPLATE`.

## Autres distributions (18 décembre 2026)
Dépôt public cloné dans des conteneurs podman (Ubuntu 24.04, 26.04, Fedora 45), paquets installés avec les lignes données par `installer.sh`, fichiers d'Apple prêtés en lecture seule : 39/39 partout (les 2 autres tests demandent le pilote NVIDIA). Corrigé :
- Ubuntu compile avec `_FORTIFY_SOURCE` : `realpath` dans une case de 1024 octets (xlate.c) arrêtait le chargeur aussitôt, 0/39. Pour reproduire ailleurs : `make CC="gcc -D_FORTIFY_SOURCE=3"`.
- Ubuntu 24.04 : pas de `libsdl3-dev` (apt refusait alors toute la ligne facultative) ; libadwaita 1.5 sans `Adw.Spinner`, le Launcher plantait.
- `fenetres --clavier` : `repeat_info` sans fonction (arrêt à chaque fois, sortie tronquée) et clavier demandé même s'il n'y en a pas (Mutter 46 en meurt).
- Restes d'une session tuée effacés avant le pont, et un programme « zombie » n'est plus pris pour une application ouverte.
- `cmp` n'est pas toujours installé : le test du réseau s'en passe.
Vu avec Sway (photo) et Mutter 46 (images régulières, bonnes tailles) sous Ubuntu 24.04, KWin 6.8 sous Fedora (fenêtres créées ; son écran virtuel ne rafraîchit pas, même avec weston-simple-shm). Non essayé : GNOME Shell et Plasma complets, restriction AppArmor d'Ubuntu (le noyau est celui de l'hôte), téléchargement complet de macOS, son, GPU.

## Ubuntu : AppArmor et fichiers ouverts (18 décembre 2026)
Essayé dans une machine virtuelle QEMU (image cloud Ubuntu 24.04, noyau 6.8, puis `ubuntu-desktop-minimal`), fichiers d'Apple prêtés en lecture seule par 9p : 39/39, avant et après redémarrage.
- `scripts/ubuntu-apparmor.sh` : profil `/etc/apparmor.d/tatin` (`flags=(unconfined)` + `userns`, comme celui de Chrome) pour le chemin de `loader/openmac` seulement. Le programme appartient à l'utilisateur : un logiciel malveillant lancé sous son compte pourrait le remplacer et profiter de l'autorisation ; c'est moins large que de couper la protection avec `sysctl`. `--bloque` sert à `installer.sh` et à `tools/app.sh`. Ubuntu accepte `unshare` et refuse ensuite `setgroups` ou `uid_map`.
- Limite de fichiers ouverts : 1024 sous Ubuntu, donc `SELF_FD` (3010) n'existait pas et aucun programme macOS ne pouvait en lancer un autre. `main.c` relève la limite ; `tests/run-all.sh` tourne désormais avec 1024.
- GNOME Shell 46 : Launcher dans le menu, TextEdit, clavier, menu, copie vers Linux, déplacement, redimensionnement par le bord, fermeture.

## KDE Plasma (19 décembre 2026)
Essayé dans une machine virtuelle QEMU (Ubuntu 26.04, noyau 7.0, Plasma 6.6.7, AppArmor actif) : 39/39. Marchent : Launcher, TextEdit, Navigateur, Réglages Système (lent la première fois), presse-papiers dans les deux sens, menus, déplacement, redimensionnement, agrandissement, demi-écran, plein écran, vue d'ensemble, échelle 125 %, bureau macOS complet. Corrigé :
- Bouton jaune et Cmd+M : la fenêtre réduite par macOS quittait la liste des fenêtres avant que le pont ne soit prévenu. `module.c` remplace `-[NSWindow miniaturize:]` : macOS ne réduit rien, Linux s'en charge.
- Feuilles (« Enregistrer ? ») : KWin garde les popups au-dessus de toutes les fenêtres, même d'autres applications. Ce sont maintenant des sous-surfaces ; une feuille plus large que sa fenêtre reste un popup.
- Menus des panneaux Ouvrir et Enregistrer (format, dossier) : invisibles partout, car ils appartiennent à `openAndSavePanelService`. Le module y est chargé aussi (`OPENMAC_AUXILIAIRE`, fichier `<pid>.aux`) et ne montre que ses menus.
- Icônes : la vue d'ensemble de KWin ne cherche le fichier .desktop que par son nom, d'où le nouvel `app_id`.

Feuilles vérifiées aussi sous Hyprland 0.53. Un plantage de WindowServer, vu une fois, est expliqué et corrigé plus bas.

## Écran Linux agrandi : Retina (19 décembre 2026)
À 125 % ou 200 %, les fenêtres étaient floues : macOS dessinait un pixel par point et Linux agrandissait l'image.
- `tools/fenetres --ecran` écrit maintenant « LxH échelle ». Si un écran de Linux dépasse 105 %, la taille est doublée et l'échelle vaut 2 (`OPENMAC_ECHELLE`). Au-delà de 3072x1728 points, on reste à l'échelle 1 (flou). `RETINA=0 tools/app.sh …` s'en passe.
- macOS ne propose de modes Retina que si la taille **par défaut** de l'écran est de classe 4K (ni la plus grande, ni la taille physique, ni `DisplayResolutionEnabled`, ni une fiche `scale-resolutions` n'y changent rien). `fb.c` démarre donc en 3840x2160 au moins et ajoute la taille voulue ; la première application y passe (`module.c`, `regler_echelle`, `OPENMAC_RETINA`).
- Positions, tailles et pointeur restent en points, qui sont les pixels logiques de Wayland ; seules les images sont doubles (`fen.ech`, `wl_surface_set_buffer_scale`). Une application sans images Retina reste à 1.
- En mode fenêtres, un changement de mode n'est plus retenu pour le bureau complet.

Essayé : Plasma 6.6 à 125 % et 200 % (démarrage et changement en cours de route) et à 100 % ; sans fenêtre, 5120x2880 avec la carte graphique. Limites : l'échelle est lue au démarrage de macOS ; l'écran macOS a au moins 1024x768 points ; le bureau complet (`bureau.sh`) reste à l'échelle 1.

## Trous du cache dyld, pointeur (19 décembre 2026)
- **Plantage rare de WindowServer** (tout macOS se fermait) : dyld considère que toute adresse entre le début et la fin du cache lui appartient. Or le cache laisse une vingtaine de trous, et Linux y plaçait des projections une fois plein l'espace au-dessus (environ 2 Go libres dans WindowServer). Une bibliothèque tombée là était chargée mais introuvable (`dyld_image_header_containing_address` -> NULL). `dsc.c` réserve maintenant ces trous (`boucher_trous`). Reproduit à l'identique, puis gardé dans les tests (`tests/trous.c`). Cela pouvait toucher n'importe quel programme gourmand en adresses.
- **Pointeur en double dans la barre des menus** : la barre est découpée dans l'écran de macOS, où WindowServer dessinait son pointeur, un peu en retard sur celui de Linux. `module.c` le cache (`CGDisplayHideCursor`, avec la propriété `SetsCursorInBackground`), et de nouveau quand un menu le remontre. La forme du pointeur suit toujours. Le bureau complet garde le sien.

## Glisser-déposer de Linux vers macOS (19 décembre 2026)
Fichiers, texte, HTML, RTF, images et adresses web, lâchés sur une fenêtre macOS.
- C'est un **vrai glissement macOS**, pas une imitation de `NSDraggingInfo`. À l'entrée du pointeur, `pont.c` lit les données et les écrit dans `glisse-<n>.*` ; `module.c` pose sous le pointeur une fenêtre transparente de 8x8 points ; l'appui que le pont envoie y déclenche `beginDraggingSessionWithItems:`. Les mouvements suivent, puis le relâchement. macOS choisit la vue et l'opération (`draggingSession:endedAtPoint:operation:`), rendue à Linux (`wl_data_offer_finish`, ou refus). Étapes : `glisse_avancer`, visibles avec `BAVARD=1`.
- L'original n'est jamais déplacé : seules copie et liaison sont proposées.
- Fichiers hors du dossier personnel : copiés dans les Téléchargements de macOS (`tools/fichiers.py --glisser`), dès le survol car macOS veut le chemin au départ ; copie effacée si le dépôt n'a pas lieu. Dossiers hors du dossier personnel : refusés, avec un message.
- L'image du glissement (niveau 500) est une fenêtre de l'application : montrée, elle passait sous le pointeur et prenait le dépôt. Échap n'annule pas un glissement en cours : on lâche sur la barre des menus.
- Corrigé au passage : fermer depuis Linux un projet GarageBand modifié le figeait. `performClose:`, lancé depuis la file principale, y attendait la réponse à « Voulez-vous enregistrer ? », que nos relevés bloqués ne montraient pas. `plus_tard` passe par un minuteur.

Essayé dans un Hyprland imbriqué (`tests/banc-fenetres/source.py`, GTK 4) : TextEdit, Aperçu (image devenue page d'un PDF), GarageBand (piste créée, son posé sur une piste). Limites : le panneau Ouvrir refuse le dépôt ; Linux montre toujours « accepté » avant de lâcher ; Mail, KDE, GNOME et les navigateurs n'ont pas été essayés ; le bureau complet n'est pas concerné. Dans l'autre sens : section suivante.

## Glisser-déposer de macOS vers Linux (19 décembre 2026)

- `module.c` repère la fenêtre de niveau 500 (l'image du glissement) de sa propre application, écrit l'image et les données (`tirer`), et `pont.c` lance un glissement Wayland avec le même appui (`tire_debut`). Le glissement macOS continue tant que le pointeur est sur une fenêtre macOS : les déplacements internes restent ceux d'AppKit. Les chemins macOS deviennent des adresses Linux à la lecture (`tools/fichiers.py --sortir`).
- **Fichiers promis** (page d'Aperçu, région de GarageBand) : l'application ne les écrit qu'une fois le glissement macOS fini. Environ 230 ms après la sortie des fenêtres macOS, on le termine donc sur une fenêtre invisible (`accueillir`), qui reçoit les promesses dans `~/Library/Caches/org.openmac.glisse` (vidé après un jour). Elle est au niveau 450 : macOS cherche la destination *sous* l'image du glissement (500).
- Dans l'application d'où part le glissement, ne jamais appeler `pasteboardItems` sur son presse-papiers : Aperçu ne sait plus réordonner ses pages. `types`, `stringForType:` et `propertyListForType:` suffisent.
- Aperçu accroche (`objc_setAssociatedObject`) les pages sorties à l'objet presse-papiers du glissement ; le fichier Linux déposé ensuite était ignoré au profit de la page. On décroche au début de chaque glissement venu de Linux.
- La fenêtre source ou d'accueil n'est annoncée prête que lorsque macOS l'affiche au bon endroit (`publier`) : l'appui simulé partait parfois trop tôt, dans GarageBand.
- Trois défauts plus anciens corrigés au passage : GarageBand **quittait tout seul** en ouvrant un projet (le pont le croyait sans fenêtre, donc fermé : voir `occupe` et le délai de 6 s) ; son écran de démarrage restait affiché avec un projet sur une moitié d'écran ; une fenêtre agrandie puis réduite avant que macOS ait obéi gardait la mauvaise taille (`env_l`, `env_h`).
- Essayé sous Hyprland avec Nautilus et une cible GTK (`tests/banc-fenetres/cible.py`). Un PDF glissé d'Aperçu vers la barre d'onglets d'un navigateur Linux s'ouvre aussi (essai à la vraie souris, 20 décembre). Pas essayés : KDE, GNOME, Mail. Une image incorporée à un texte de TextEdit ne sort pas (jamais réussi).

## Spotlight des applications (20 décembre 2026)

macOS a deux moteurs : `corespotlightd` (contenu des applications) et `mds` (fichiers du disque).

- **`corespotlightd` marche** : lancé à la demande (`tools/lanceur.py`), index dans `~/Library/Metadata/CoreSpotlight`. Avec `-U`, comme les applications : sinon « Caller uid doesn't match daemon uid » et suppressions refusées (CSIndexErrorDomain -1003).
- Ajouts au chargeur : `thread_get_exception_ports` (3614), `__pthread_chdir`/`__pthread_fchdir` (dossier courant par fil : `unshare(CLONE_FS)`), `msync`, `link`, `guarded_write_np`, `guarded_writev_np`, `fsctl` (refusé), F_BARRIERFSYNC, F_RDADVISE.
- Un client doit avoir une identité : celle de sa signature (csops 11). Programme non signé : refusé sans réponse.
- Vérifié : `tests/spotlight.c` (hors `run-all.sh` : il lui faut une session et un paquet .app signé), puis Notes, index vide et redémarrage compris. Essai témoin sans le moteur : « Aucun résultat ».
- **Mail** : marche, grâce à deux ajouts, tous deux nécessaires.
  - Le fichier témoin `/Library/Application Support/Apple/Spotlight/MailUsesCoreSpotlight` (vide, créé par `taches/construire.sh`). Sans lui, `corespotlightd` refuse tout ce qui vient de Mail (`blocklistCheck`, CSIndexErrorDomain -1000), sans rien écrire dans ses journaux.
  - `taches/taches.c` : service `com.apple.xpc.activity.unmanaged`, le planificateur de tâches de fond (UserEventAgent sur un Mac). Sans lui, seuls les messages arrivés pendant que Mail est ouvert sont indexés. Une connexion par tâche : critères `{name, _SequenceNumber, Interval, Delay, Repeating…}`, puis états `{state}`, chacun attendant un accusé `{state}`. Départ : `{run: true, name, _SequenceNumber, XPCEventName, XPCEventStreamName}`. Seules les tâches d'indexation de Mail sont exécutées (liste `permises`) ; les autres attendent, comme avant.
- **Réserve de threads** (`loader/workq.c`) : 512 threads en tout, dont 64 pour les travaux ordinaires, comme XNU. Avec 64 en tout, Mail se figeait parfois : 1500 nouveaux messages, autant d'appels au service de notifications (absent), et plus aucun thread pour la file qui devait les libérer. Test : `tests/reserve.c`.
- Essayé avec `tests/courrier/courrier.py` : 3 messages, puis 1500 (mot présent dans un seul, retrouvé). Pas essayé : un vrai fournisseur, les pièces jointes. Appel système 494 (`persona`) : répond ESRCH.
- **Fichiers** : `mds` s'arrête sur une instruction illégale à l'entrée même de `main` (fichier intact, empreintes de signature vérifiées). Cause inconnue. `mds_stores` et les autres programmes démarrent.

## Notifications (20 décembre 2026)

Les notifications des applications macOS sont montrées par le bureau Linux (`org.freedesktop.Notifications`). Le vrai démon (`usernoted`) les confierait au Centre de notifications d'Apple et à ses fenêtres : il est remplacé par un petit service.

- `notifications/service.m` : service macOS `com.apple.usernotifications.listener` (NSXPC). Les interfaces viennent de `+[UNUserNotificationService serverInterface]` et `clientInterface`. Il garde les notifications livrées et prévues (délai, date), donne l'autorisation sans rien demander (le bureau Linux permet de filtrer) et lit les boutons dans l'`Info.plist` de l'application (`UNUserNotificationCenter/UNDefaultCategories`).
- `tools/notifications.py` : lancé par `lanceur.py`, il démarre le service dans openmac et échange avec lui une ligne JSON par message. Plus de 5 notifications d'une application sans 10 s de calme : une seule, avec le nombre, pour les suivantes.
- Application sous les yeux de l'utilisateur (fichier `devant`, tenu par `fenetres/pont.c`) : c'est elle qui décide (`willPresentNotification`) ; Mail n'affiche alors rien, comme sur un Mac.
- Clic : la réponse part sur la connexion de l'application, ou vers `com.apple.usernotifications.delegate.<identifiant>` ; application fermée : elle est relancée et reçoit la réponse dès qu'elle écoute. La signature du bloc de réponse est vérifiée à l'arrivée (sans argument sur la connexion, BOOL pour le délégué), sinon le message est jeté.
- Premier plan : le jeton du bureau Linux (`ActivationToken`) passe par le fichier `active` et `xdg_activation_v1`. Hyprland ignore ces demandes par défaut (`misc:focus_on_activate`) : `hyprctl` en secours.
- Essayé dans un bureau imbriqué, avec un faux service Linux et `tests/courrier/courrier.py` : clic, Répondre, Marquer comme lu, Supprimer, message lu dans Mail (la notification disparaît), rafale de 30, Mail fermé, notifications programmées.
- Pas fait : réponse tapée dans la notification, images, son de la notification, ancienne API (`NSUserNotification`), notifications envoyées par les serveurs d'Apple (push). Non vérifié : `com.apple.usernotifications.delegate.…`, ActivationToken sous KDE et GNOME.
- Vu au passage, avec ou sans ce service : quitter Mail 12 s après l'arrivée d'un message le fait manquer à l'ouverture suivante ; il revient à celle d'après. Pas de problème après 60 s.
