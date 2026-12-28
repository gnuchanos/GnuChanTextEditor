# GnuChanTextEditor

İki sürüm:
- **GnuChanTextEditor-gui**: X11 (Xlib + Xft) grafik metin düzenleyici.
- **GnuChanTextEditor-tui**: Terminal metin düzenleyici (nano yerine kullanılabilir), temel vim komutları (`:w`, `:q`, `:wq`, `:q!`), izin yoksa `sudo tee` ile kaydetme desteği.

## Derleme / Kurulum

`makefile.py` gerekli kütüphaneleri kontrol eder/kurar (pacman/apt/dnf).

```bash
# Bağımlılıkları kontrol et/kur
python3 makefile.py deps

# Sadece derleme testi (kurulum yok)
python3 makefile.py build

# Sisteme kur
python3 makefile.py install

# Sistemden kaldir
python3 makefile.py uninstall
```

Bayraklar: `--build`, `--install`, `--deps`, `--clean`, `--uninstall`.

## TUI kısayolları

- `i/a/o/O` ekleme modu, `Esc` normal mod
- `h/j/k/l` veya ok tuşları hareket, `gg/G` baş/son
- `dd` satır sil/kes, `yy` kopyala, `p/P` yapıştır, `x` karakter sil
- `V` görsel satır modu (`y/d/Esc`)
- `/` ara, `n` sonraki, `:%s/eski/yeni/g` değiştir
- `u` geri al, `Ctrl+R` yinele
- `:w` kaydet, `:q` çık, `:wq` kaydet+çık, `:q!` zorla çık, `:w!` sudo kaydet
- `:e dosya`, `:ls`, `:bn/:bp/:b <n>`, `:bd`
- `Ctrl+S` kaydet, `Ctrl+Q` çık

## GUI kısayolları

- `Ctrl+O` Aç, `Ctrl+S` Kaydet, `Ctrl+Shift+S` Farklı Kaydet
- `Ctrl+F` Bul, `Ctrl+H` Değiştir, `Ctrl+L` Satıra git
- `Ctrl+Z` Geri al, `Ctrl+Y` Yinele
- `Ctrl+R` Yapılandırma/tema yeniden yükle
- `F1` Yardım, `F2` Satır no, `F4` Sekme genişliği

GUI yapılandırma: `~/.config/GnuChanTextEditor/config.conf` (GnuChanSettings global tema/dil ile uyumlu).
