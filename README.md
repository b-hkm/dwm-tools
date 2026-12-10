# !!DISCLAIMER: AI was used
# dwm tools

Two small programs for a dwm / terminal workflow:

- **dwmfm** — a tiny full-screen terminal file manager (single C file, libc only).
- **viewer** — a PNG/JPEG image viewer with keyboard browsing, zoom and pan.

Both are built and installed from the Makefile in this directory.

## Requirements

| Program | Build dependencies |
|---|---|
| `dwmfm` | a C compiler (`cc`), libc |
| `viewer` | `glfw3`, `glew`, `libpng`, `libjpeg`, OpenGL, `pkg-config` |

On Debian/Ubuntu:

```sh
sudo apt install build-essential pkg-config \
    libglfw3-dev libglew-dev libpng-dev libjpeg-dev
```

`dwmfm` optionally uses helper programs at run time (`less`, `chafa`,
`mpv`, `pdftoppm`, `xdg-open`, ...) for previews and opening files; see
`man dwmfm`.

## Build and install

```sh
make
make install PREFIX="$HOME/.local"
```

`PREFIX=/usr/local` (the default) installs system-wide and needs `sudo`.
`$HOME/.local` needs no privileges and is usually already in `PATH` and
`MANPATH`.

Binaries and man pages installed:

```
$PREFIX/bin/dwmfm
$PREFIX/bin/viewer
$PREFIX/share/man/man1/dwmfm.1
$PREFIX/share/man/man1/viewer.1
```

## dwmfm

```sh
dwmfm [path]
```

A directory argument starts the browser there.  A file argument opens a
text file in `$VISUAL`/`$EDITOR` (or `vi`), or hands anything else to
`xdg-open`.  On quit it prints the current directory on stdout, so:

```sh
cd -- "$(dwmfm)"
```

leaves the calling shell where you quit.  The TUI is drawn on stderr;
only the final path goes to stdout.

| Key | Action |
|---|---|
| `j`/`k`, arrows | move |
| `h`/`l`, arrows, `Enter` | parent / open |
| `v` | preview (image, video, PDF, text) |
| `.` | toggle hidden files |
| `/` | filter |
| `s` | sort: name / size / date |
| `g`/`G`, Home/End | first / last |
| PgUp/PgDn, `^U`/`^D` | page |
| `D` / `r` / `m` / `n` | delete / rename / mkdir / new file |
| `!` | shell command |
| `q`, `^C` | quit |

## viewer

```sh
viewer            # browse the current directory
viewer ~/Pictures  # browse another directory
viewer pic.jpg    # start on one image
```

Formats are detected from file contents, so a JPEG named `.png` still
opens.  The playlist is every PNG/JPEG in the directory, sorted by name.

| Key | Action |
|---|---|
| `←`/`→`, `p`/`n`, space, PgUp/PgDn | previous / next image |
| Home / End | first / last image |
| wheel, `+`/`-` | zoom |
| drag (left/middle button) | pan |
| `0` | fit to window |
| `1` | actual size (1:1) |
| `f` / F11 | fullscreen |
| Esc / `q` | quit |

## Notes

`dwmfm` used to be called `dfm`; that name collides with the unrelated
`/usr/games/dfm`, hence the rename.

## License

Public domain, under the [Unlicense](LICENSE). Do whatever you want
with it; no attribution required.
