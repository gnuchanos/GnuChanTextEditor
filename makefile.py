#!/usr/bin/env python3
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SRC = ROOT / "src"
BUILD = ROOT / "build"

GUI_SRC = [SRC / "gui/gnuchan-texteditor-gui.c", SRC / "gui/gnuchan_lang.c"]
TUI_SRC = [SRC / "tui/gnuchan-texteditor-tui.c", SRC / "tui/gnuchan_lang.c"]

GUI_BIN = BUILD / "GnuChanTextEditor-gui"
TUI_BIN = BUILD / "GnuChanTextEditor-tui"

PREFIX = Path("/usr/local")
BINDIR = PREFIX / "bin"


def run(cmd, check=True, **kw):
    print("+", " ".join(cmd))
    return subprocess.run(cmd, check=check, **kw)


def which(name):
    return shutil.which(name) is not None


def pkg_installed_arch(pkg):
    r = subprocess.run(["pacman", "-Qi", pkg], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return r.returncode == 0


def pkg_installed_deb(pkg):
    r = subprocess.run(["dpkg", "-s", pkg], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return r.returncode == 0


def detect_pm():
    if which("pacman"):
        return "pacman"
    if which("apt-get"):
        return "apt"
    if which("dnf"):
        return "dnf"
    return None


def ensure_deps():
    pm = detect_pm()
    if pm is None:
        print("Uyari: Paket yoneticisi bulunamadi, kutuphane kontrolu atlandi.")
        return

    common_arch = ["base-devel", "pkgconf"]
    common_deb = ["build-essential", "pkg-config"]
    common_dnf = ["gcc", "make", "pkgconf-pkg-config"]

    gui_arch = ["libx11", "libxft", "fontconfig"]
    gui_deb = ["libx11-dev", "libxft-dev", "libfontconfig-dev"]
    gui_dnf = ["libX11-devel", "libXft-devel", "fontconfig-devel"]

    if pm == "pacman":
        needed = []
        for p in common_arch + gui_arch:
            if not pkg_installed_arch(p):
                needed.append(p)
        if needed:
            run(["sudo", "pacman", "-S", "--needed", "--noconfirm"] + needed)
        else:
            print("Kutuphaneler tamam (pacman).")
    elif pm == "apt":
        needed = []
        for p in common_deb + gui_deb:
            if not pkg_installed_deb(p):
                needed.append(p)
        if needed:
            run(["sudo", "apt-get", "update"], check=False)
            run(["sudo", "apt-get", "install", "-y"] + needed)
        else:
            print("Kutuphaneler tamam (apt).")
    elif pm == "dnf":
        pkgs = common_dnf + gui_dnf
        run(["sudo", "dnf", "install", "-y"] + pkgs)
    else:
        print("Uyari: desteklenmeyen paket yoneticisi.")


def pkg_config_flags():
    cflags = subprocess.check_output(["pkg-config", "--cflags", "x11", "xft"], text=True).strip().split()
    libs = subprocess.check_output(["pkg-config", "--libs", "x11", "xft"], text=True).strip().split()
    return cflags, libs


def build():
    ensure_deps()
    BUILD.mkdir(parents=True, exist_ok=True)
    cc = os.environ.get("CC", "cc")

    cmd = [cc, "-Wall", "-Wextra", "-O2", "-I" + str(SRC / "tui"), "-o", str(TUI_BIN)] + [str(s) for s in TUI_SRC]
    run(cmd)
    print(f"OK: {TUI_BIN}")

    cflags, libs = pkg_config_flags()
    cmd = [cc, "-Wall", "-Wextra", "-O2"] + cflags + ["-I" + str(SRC / "gui"), "-o", str(GUI_BIN)] + [str(s) for s in GUI_SRC] + libs
    run(cmd)
    print(f"OK: {GUI_BIN}")


def install():
    build()
    run(["sudo", "install", "-Dm755", str(TUI_BIN), str(BINDIR / "GnuChanTextEditor-tui")])
    run(["sudo", "install", "-Dm755", str(GUI_BIN), str(BINDIR / "GnuChanTextEditor-gui")])
    run(["sudo", "ln", "-sf", str(BINDIR / "GnuChanTextEditor-tui"), str(BINDIR / "gcte-tui")])
    run(["sudo", "ln", "-sf", str(BINDIR / "GnuChanTextEditor-gui"), str(BINDIR / "gcte-gui")])
    run(["sudo", "ln", "-sf", str(BINDIR / "GnuChanTextEditor-gui"), str(BINDIR / "gnuchan-texteditor")])
    desktop = ROOT / "gnuchan-texteditor.desktop"
    if desktop.exists():
        run(["sudo", "install", "-Dm644", str(desktop), "/usr/share/applications/gnuchan-texteditor.desktop"])
    desktop_tui = ROOT / "gnuchan-texteditor-tui.desktop"
    if desktop_tui.exists():
        run(["sudo", "install", "-Dm644", str(desktop_tui), "/usr/share/applications/gnuchan-texteditor-tui.desktop"])
    print("Kurulum tamam.")
    print("  GnuChanTextEditor-tui  (terminal / nano+vim temel)")
    print("  GnuChanTextEditor-gui  (X11)")
    print("  gnuchan-texteditor     (gui uyumluluk linki)")


def clean():
    if BUILD.exists():
        shutil.rmtree(BUILD)
        print("Temizlendi.")


def uninstall():
    targets = [
        BINDIR / "GnuChanTextEditor-tui",
        BINDIR / "GnuChanTextEditor-gui",
        BINDIR / "gcte-tui",
        BINDIR / "gcte-gui",
        BINDIR / "gnuchan-texteditor",
        Path("/usr/share/applications/gnuchan-texteditor.desktop"),
        Path("/usr/share/applications/gnuchan-texteditor-tui.desktop"),
    ]
    for t in targets:
        run(["sudo", "rm", "-f", str(t)], check=False)
    print("Kaldirma tamam.")


def main():
    p = argparse.ArgumentParser(description="GnuChanTextEditor build/install")
    p.add_argument("action", nargs="?", choices=["build", "install", "clean", "deps", "uninstall"],
                   help="build=test derleme, install=sisteme kur, deps=kutuphaneleri kontrol et/kur, clean=temizle, uninstall=kaldir")
    p.add_argument("--build", action="store_true", help="sadece derle/test et")
    p.add_argument("--install", action="store_true", help="sisteme kur")
    p.add_argument("--deps", action="store_true", help="kutuphaneleri kontrol et/kur")
    p.add_argument("--clean", action="store_true", help="build temizle")
    p.add_argument("--uninstall", action="store_true", help="sistemden kaldir")
    p.add_argument("--version", action="store_true", help="surum")
    args = p.parse_args()
    if args.version:
        print("GnuChanTextEditor makefile.py 1.0")
        return
    action = args.action
    if args.build: action = "build"
    if args.install: action = "install"
    if args.deps: action = "deps"
    if args.clean: action = "clean"
    if args.uninstall: action = "uninstall"
    if not action:
        p.print_help(); sys.exit(1)
    if action == "deps":
        ensure_deps()
    elif action == "build":
        build()
    elif action == "install":
        install()
    elif action == "clean":
        clean()
    elif action == "uninstall":
        uninstall()


if __name__ == "__main__":
    main()
