<p align="center"><img src="images/logo.png" width="180" alt="Logo de Tatin : une tarte aux pommes vue de dessus, avec une part en moins"></p>

# Tatin

[English](README.md) | **Français**

**Faire tourner de vraies applications macOS sur Linux, chacune dans sa fenêtre Wayland, sans machine virtuelle.**

![Un bureau Linux avec le Navigateur (WebKit) du projet, TextEdit et la Calculatrice de macOS à côté d'un terminal Linux](images/applications-fr.png)

> **Projet expérimental.** Il a été développé et essayé sur une seule machine, avec une seule version de macOS.
> Attends-toi à des pannes, et garde une copie des documents que tu ouvres avec.

> [!IMPORTANT]
> **Développé avec un agent IA.** Presque tout le code, les tests et la documentation de ce dépôt ont été écrits par Claude, le modèle
> d'IA d'Anthropic, avec Claude Code. Une personne dirige le projet : elle choisit ce qui est fait, l'essaie sur sa machine et décide
> de ce qui est publié. Le code n'a pas été audité par des experts indépendants : lis-le avant de lui confier quoi que ce soit d'important.

## Comment ça marche

*Le nom vient de la tarte Tatin, la tarte aux pommes renversée. Le projet s'appelait OpenMac : le chargeur et les fichiers internes
gardent le nom `openmac`.*

- `openmac` (`proto/loader`) charge les programmes macOS et répond à leurs appels au noyau à la place de XNU : fichiers,
  mémoire, threads, messages Mach, IOKit, réseau… Il fonctionne sans droits administrateur, grâce au *Syscall User
  Dispatch* et aux espaces de noms de Linux.
- Au-dessus, ce sont les bibliothèques et services d'Apple eux-mêmes, téléchargés chez Apple ou copiés depuis ton macOS.
- Le mode fenêtres (`proto/fenetres`) montre chaque fenêtre macOS comme une fenêtre Wayland ordinaire, avec un
  presse-papiers commun.
- Le **Launcher** (`proto/launcher`) démarre macOS, ouvre, installe et désinstalle les applications.

## Ce qu'il faut

- Un processeur x86_64 avec AVX2 (Intel Haswell, AMD Zen, ou plus récent) et Linux 5.11 ou plus récent.
- Une session Wayland. Au quotidien, seul Hyprland sous CachyOS a été essayé. Dans une machine virtuelle
  Ubuntu 24.04 avec GNOME et une autre Ubuntu 26.04 avec KDE Plasma 6.6, le Launcher et TextEdit marchent (clavier, souris, menus,
  copie vers Linux). L'installation et les tests automatiques passent aussi dans un conteneur Fedora 45. Avec un affichage
  agrandi (125 %, 200 %…), macOS dessine en Retina et les applications restent nettes.
- Sous Ubuntu, une autorisation à donner une seule fois : `sudo bash scripts/ubuntu-apparmor.sh`. Ubuntu interdit par défaut aux
  programmes les « espaces de noms utilisateur », dont Tatin a besoin ; ce script les autorise pour le seul chargeur de Tatin
  (`--retirer` pour annuler).
- macOS 26.7.2 (25G332), la seule version essayée. Le script le télécharge depuis les serveurs d'Apple (10 Go), ou le copie d'une
  partition où il est déjà installé, en version Intel. Il faut alors [apfs-fuse](https://github.com/sgan81/apfs-fuse).
- 30 Go libres.
- Facultatif, pour Metal (Échecs, Plans, GarageBand…) : une carte NVIDIA GTX 16, RTX 20 ou plus récente, avec le pilote de
  NVIDIA sous Linux. Seule une RTX 2070 SUPER a été essayée.

## Installation

```sh
./installer.sh --verifier --telecharger   # dit ce qui manque, sans rien écrire
./installer.sh --telecharger              # télécharge macOS, compile, teste, ajoute le Launcher au menu
```

`scripts/telecharger-macos.py` lit l'installateur complet de macOS (18 Go) directement chez Apple et n'en prend que les parties
utiles. Chaque morceau est contrôlé, et un téléchargement interrompu reprend où il en était. Aucun droit administrateur n'est
demandé. Le jour où Apple retirera cette version de ses serveurs, cette option ne marchera plus.

**Depuis une partition macOS**, sans téléchargement :

```sh
sudo bash scripts/mount-macos-ro.sh       # monte la partition macOS, en lecture seule
./installer.sh
sudo bash scripts/mount-macos-ro.sh --umount
```

Si tes volumes macOS sont montés ailleurs, indique-les avec `--systeme` et `--preboot` (`./installer.sh --aide`).

Le script peut être relancé : il reprend une copie interrompue et recompile après une mise à jour.

**Carte NVIDIA.** L'accélération utilise le [pilote Metal de NullMoth](https://github.com/nullmoth/nvidia-macos-driver), un
projet séparé (licence PolyForm Noncommercial : usage non commercial). Télécharge `nullmoth-nvidia-X.tar.gz` (version
3.4.1 essayée), puis :

```sh
./installer.sh --pilote-gpu nullmoth-nvidia-3.4.1.tar.gz
```

## Utilisation

Ouvre **Launcher macOS** dans ton menu d'applications, ou dans un terminal :

```sh
proto/tools/app.sh TextEdit            # une application
proto/tools/app.sh --arret             # ferme macOS et ses applications
proto/tools/bureau.sh                  # le bureau macOS complet, dans une fenêtre
```

![Le Launcher et sa liste d'applications macOS, à côté d'Échecs, dessiné avec Metal](images/launcher-fr.png)

Dépose un `.dmg`, un `.pkg` ou un `.zip` dans le Launcher pour installer une application. Elle doit contenir une version Intel.

**À savoir avant de l'utiliser.** Les applications macOS tournent avec tes droits. Ton dossier personnel Linux leur est
visible dans `/Users/mac/Linux`, sans ses éléments cachés ; `OPENMAC_DOSSIER_LINUX= ` (vide) le retire. Ce n'est pas un bac
à sable : n'ouvre que des applications de confiance.

## Ce qui marche, ce qui ne marche pas

| | |
|---|---|
| Marche | TextEdit, Calculatrice, Aperçu, Échecs, Plans, Météo, Bourse, Moniteur d'activité, Mail (IMAP et SMTP, essayé avec un serveur local), GarageBand, Navigateur (WebKit), son, Internet, « Ouvrir avec », glisser-déposer entre Linux et macOS, dans les deux sens (mode fenêtres), recherche dans Notes et Mail, notifications des applications affichées par le bureau Linux (essayé avec Mail) |
| Ne marche pas | la recherche de fichiers Spotlight (Finder, panneaux Ouvrir), iCloud, App Store, la liste de Contacts |
| Sans carte NVIDIA | Les applications ordinaires s'affichent, celles qui exigent Metal (GarageBand…) non |
| Langue | Les applications macOS suivent la langue et le clavier du système (essayé en français, anglais et allemand) ; l'installateur et le Launcher sont en français ou en anglais |

Le détail technique, jour par jour, est dans [proto/README.md](proto/README.md).

## Désinstallation

Ferme macOS, lance `proto/tools/menu.py --retirer` pour enlever ses applications du menu, puis supprime le dossier du projet et
`~/.local/share/applications/org.openmac.*`. **Tes documents macOS sont dans `apple-binaries/donnees/maison` : mets-les
de côté avant.**

## Signaler un problème

Lance `./installer.sh --rapport`, relis le fichier `tatin-report.txt` qu'il écrit, puis ouvre [un signalement](https://github.com/ewansapps/Tatin/issues/new/choose),
en français ou en anglais. Le rapport décrit ton système, les vérifications de l'installateur et les adresses des plantages, sans les
noms ni les chemins personnels. La commande n'envoie rien toute seule. Dire qu'une application marche, ou sur quelle distribution, aide autant.

## Contribuer

- `proto/tests/run-all.sh` doit passer en entier.
- `apple-binaries/` contient des fichiers d'Apple et tes données (documents, mots de passe de Mail). Il est ignoré par git : ne
  le publie jamais, et n'ajoute aucun extrait de binaire d'Apple.
- Pas de désassemblage ni de décompilation des programmes d'Apple : on travaille avec ses sources ouvertes, la documentation
  publique et l'observation de ce que font les programmes.

## Licences et mentions légales

- Tatin est publié sous [licence MIT](LICENSE), sauf les fichiers suivants, qui gardent la leur.
- `proto/loader/ksyn/kern_synch.c` et `synch_internal.h` viennent de libpthread (Apple), modifiés, sous
  [APSL 2.0](LICENCES/APSL-2.0.txt). Les modifications sont décrites en tête du fichier.
- `proto/tests/banc-fenetres/*.xml` : protocoles Wayland, sous la licence indiquée dans chaque fichier.
- Formats et numéros : sources ouvertes d'Apple (XNU, dyld, libpthread, IOKitUser, IOGraphics, IOHIDFamily, mDNSResponder), et
  observations publiées par les projets [Darling](https://github.com/darlinghq/darling) et NullMoth.
- Le logo a été fait avec un générateur d'images par IA.
- Les captures montrent l'article [Tarte Tatin](https://fr.wikipedia.org/wiki/Tarte_Tatin) de Wikipédia : son texte est sous CC BY-SA 4.0,
  et ses photos sous les licences indiquées sur leurs pages.
- macOS est soumis au contrat de licence d'Apple, qui limite notamment les machines sur lesquelles il peut être utilisé. À toi
  de vérifier que ton usage est permis.

Projet indépendant, sans lien avec Apple, NVIDIA, Darling ou NullMoth. macOS, Mac, GarageBand et Metal sont des marques d'Apple Inc.
