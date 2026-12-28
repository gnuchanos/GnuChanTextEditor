# Maintainer: GnuChan
pkgname=gnuchan-texteditor
pkgver=1.0
pkgrel=1
pkgdesc="GnuChan Text Editor (GUI + TUI)"
arch=('x86_64')
url="https://github.com/GnuChan/GnuChanTextEditor"
license=('GPL3')
depends=('libx11' 'libxft' 'fontconfig')
makedepends=('python' 'pkgconf')
source=()
sha256sums=()

build() {
  cd "$startdir"
  python3 makefile.py build
}

package() {
  cd "$startdir"
  install -Dm755 build/GnuChanTextEditor-gui "$pkgdir/usr/bin/GnuChanTextEditor-gui"
  install -Dm755 build/GnuChanTextEditor-tui "$pkgdir/usr/bin/GnuChanTextEditor-tui"
  ln -sf GnuChanTextEditor-gui "$pkgdir/usr/bin/gcte-gui"
  ln -sf GnuChanTextEditor-tui "$pkgdir/usr/bin/gcte-tui"
  ln -sf GnuChanTextEditor-gui "$pkgdir/usr/bin/gnuchan-texteditor"
  install -Dm644 gnuchan-texteditor.desktop "$pkgdir/usr/share/applications/gnuchan-texteditor.desktop"
  install -Dm644 gnuchan-texteditor-tui.desktop "$pkgdir/usr/share/applications/gnuchan-texteditor-tui.desktop"
}
