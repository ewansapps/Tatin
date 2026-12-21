<p align="center"><img src="images/logo.png" width="180" alt="Tatin logo: an apple tart seen from above, with one slice missing"></p>

# Tatin

**English** | [Français](README.fr.md)

**Run real macOS apps on Linux, each in its own Wayland window, without a virtual machine.**

![A Linux desktop with Navigateur (the project's WebKit browser), TextEdit and Calculator from macOS next to a Linux terminal](images/applications-en.png)

> **Experimental project.** It has been developed and tested on a single machine, with a single version of macOS.
> Expect breakage, and keep a copy of any document you open with it.
>
> The macOS apps follow your system's language and keyboard layout. The installer and the Launcher are in English or French; the
> code comments and technical notes are in French.

> [!IMPORTANT]
> **Built with an AI agent.** Almost all of the code, tests and documentation in this repository were written by Claude, Anthropic's AI
> model, through Claude Code. A human directs the project: they choose what gets built, try it on their own machine and decide what
> is published. The code has not been audited by independent experts, so read it before trusting it with anything important.

## How it works

*The name comes from the tarte Tatin, the French upside-down apple tart. The project used to be called OpenMac: the loader and the
internal files still use the name `openmac`.*

- `openmac` (`proto/loader`) loads macOS programs and answers their kernel calls in place of XNU: files, memory, threads, Mach
  messages, IOKit, networking… It runs without administrator rights, thanks to Linux's *Syscall User Dispatch* and namespaces.
- On top of it run Apple's own libraries and services, downloaded from Apple or copied from your macOS.
- Window mode (`proto/fenetres`) shows each macOS window as an ordinary Wayland window, with a shared clipboard.
- The **Launcher** (`proto/launcher`) starts macOS, and opens, installs and uninstalls apps.

## Requirements

- An x86_64 processor with AVX2 (Intel Haswell, AMD Zen, or newer) and Linux 5.11 or newer.
- A Wayland session. Only Hyprland on CachyOS has been used day to day. In an Ubuntu 24.04 virtual
  machine with GNOME and an Ubuntu 26.04 one with KDE Plasma 6.6, the Launcher and TextEdit work (keyboard, mouse, menus, copying
  to Linux). The installer and the automatic tests also pass in a Fedora 45 container. With a scaled
  display (125%, 200%…), macOS draws in Retina so apps stay sharp.
- On Ubuntu, a permission to give once: `sudo bash scripts/ubuntu-apparmor.sh`. By default Ubuntu denies programs the user namespaces
  that Tatin needs; this script allows them for Tatin's loader only (`--remove` to undo it).
- macOS 26.7.2 (25G332), the only version tested. The script downloads it from Apple's servers (10 GB), or copies it from a
  partition where the Intel version is already installed. Copying requires [apfs-fuse](https://github.com/sgan81/apfs-fuse).
- 30 GB of free space.
- Optional, for Metal (Chess, Maps, GarageBand…): an NVIDIA GTX 16, RTX 20 or newer card, with NVIDIA's Linux driver. Only an
  RTX 2070 SUPER has been tested.

## Installation

```sh
./installer.sh --check --download   # reports what is missing, writes nothing
./installer.sh --download           # downloads macOS, builds, tests, adds the Launcher to your menu
```

`scripts/telecharger-macos.py` reads the full macOS installer (18 GB) directly from Apple and only fetches the parts it needs.
Every piece is verified, and an interrupted download resumes where it left off. No administrator rights are needed. Once Apple
removes this version from its servers, this option will stop working.

**From a macOS partition**, without downloading:

```sh
sudo bash scripts/mount-macos-ro.sh       # mounts the macOS partition, read-only
./installer.sh
sudo bash scripts/mount-macos-ro.sh --umount
```

If your macOS volumes are mounted elsewhere, point to them with `--system` and `--preboot`. `./installer.sh --help` lists all the options.

The script can be run again: it resumes an interrupted copy and rebuilds after an update.

**NVIDIA card.** Acceleration uses [NullMoth's Metal driver](https://github.com/nullmoth/nvidia-macos-driver), a separate project
(PolyForm Noncommercial licence: noncommercial use only). Download `nullmoth-nvidia-X.tar.gz` (version 3.4.1 tested), then:

```sh
./installer.sh --gpu-driver nullmoth-nvidia-3.4.1.tar.gz
```

## Usage

Open **macOS Launcher** from your application menu, or use a terminal:

```sh
proto/tools/app.sh TextEdit            # open an app
proto/tools/app.sh --stop              # quit macOS and its apps
proto/tools/bureau.sh                  # the full macOS desktop, in a window
```

![The Launcher, with the list of macOS apps, next to the macOS Chess app rendered with Metal](images/launcher-en.png)

Drop a `.dmg`, `.pkg` or `.zip` onto the Launcher to install an app. The app must include an Intel version.

**Before you use it.** macOS apps run with your own rights. They can see your Linux home folder at `/Users/mac/Linux`, without
its hidden items; setting `OPENMAC_DOSSIER_LINUX=` (empty) removes it. This is not a sandbox: only open apps you trust.

## What works and what doesn't

| | |
|---|---|
| Works | TextEdit, Calculator, Preview, Chess, Maps, Weather, Stocks, Activity Monitor, Mail (IMAP and SMTP, tested with a local server), GarageBand, Navigateur (our WebKit browser), sound, Internet, "Open With", drag and drop between Linux and macOS, both ways (window mode), search in Notes and Mail, app notifications shown by the Linux desktop (tested with Mail) |
| Doesn't work | Spotlight file search (Finder, Open panels), iCloud, App Store, the Contacts list |
| Without an NVIDIA card | Ordinary apps are displayed; those that require Metal (GarageBand…) are not |
| Language | macOS apps follow your system's language and keyboard layout (tested in English, French and German); the installer and the Launcher are in English or French |

The day-by-day technical notes are in [proto/README.md](proto/README.md) (in French).

## Uninstalling

Quit macOS, run `proto/tools/menu.py --remove` to remove its apps from your menu, then delete the project folder and
`~/.local/share/applications/org.openmac.*`. **Your macOS documents are in `apple-binaries/donnees/maison`: move them somewhere
safe first.**

## Reporting a problem

Run `./installer.sh --report`, read the `tatin-report.txt` file it writes, then open [an issue](https://github.com/ewansapps/Tatin/issues/new/choose).
The report lists your system, the installer's checks and crash addresses, with names and personal paths removed. The command sends
nothing by itself. Telling us that an app works, or on which distribution, is just as useful.

## Contributing

- `proto/tests/run-all.sh` must pass in full.
- `apple-binaries/` contains Apple's files and your own data (documents, Mail passwords). Git ignores it: never publish it, and
  never add any extract of an Apple binary.
- No disassembling or decompiling of Apple's programs: we work from its open source code, public documentation and observation of
  what the programs do.

## Licences and legal notices

- Tatin is released under the [MIT licence](LICENSE), except for the following files, which keep their own.
- `proto/loader/ksyn/kern_synch.c` and `synch_internal.h` come from Apple's libpthread, modified, under the
  [APSL 2.0](LICENCES/APSL-2.0.txt). The changes are described at the top of the file.
- `proto/tests/banc-fenetres/*.xml`: Wayland protocols, under the licence stated in each file.
- Formats and constants: Apple's open source code (XNU, dyld, libpthread, IOKitUser, IOGraphics, IOHIDFamily, mDNSResponder), and
  observations published by the [Darling](https://github.com/darlinghq/darling) and NullMoth projects.
- The logo was made with an AI image generator.
- The screenshots show Wikipedia's [Tarte Tatin](https://en.wikipedia.org/wiki/Tarte_Tatin) article: its text is under CC BY-SA 4.0 and
  its photos under the licences given on their own pages.
- macOS is covered by Apple's licence agreement, which among other things limits the machines it may be used on. It is up to you
  to check that your use is permitted.

This is an independent project, not affiliated with Apple, NVIDIA, Darling or NullMoth. macOS, Mac, GarageBand and Metal are
trademarks of Apple Inc.
