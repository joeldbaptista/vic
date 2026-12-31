# vic

`vic` is a vi clone. It is derived from the vi implementation shipped with
BusyBox and rewritten toward the suckless ideal: small source, no
dependencies, predictable behaviour, and a codebase a single programmer
can hold in their head.

`vic` uses a piece tree as fundamental data structure for the text. Initially
a dynamic array was utilised but as time went by my curiosity regarding 
piece trees grow, and I decided to experiment with them. In the back of my
mind I thought if the effort to change to piece tree is small, and I can test
the changes, and `vic` keeps its efficiency, I would change the data structure.

## Background

`vic` is the 3rd iteration producing a text editor based on suckless development
principles. The main difference between `vic` and the previous two iterations 
(`eek` and `wee`) is the adoption of the "MONRAS" parsing model
(check: `src/parser.h`), that is the base for the normal mode parser.

## Build

```sh
cp src/config.def.h src/config.h  # first time only — config.h is gitignored
make                               # produces ./vic
make install                       # copies to /usr/local/bin/vic
```

Startup defaults (line numbers, syntax highlighting, escape colouring,
tabstop, cursor shapes, ...) live in `src/config.h`. Edit it and recompile to change them;
`src/config.def.h` is the upstream default.

Requirements: a C99 compiler, POSIX.1-2008, a Linux terminal. No external
libraries.

# Usage

```sh
vic file           # open file for editing
vic -R file        # open read-only
vic -c 'cmd' file  # run an ex command on startup
cmd | vic -        # read the document from a pipe
cmd | vic -p -     # same, as a pager: read-only, terminal markup stripped
```

The interface is standard vi. Editing is modal: press `i` to enter insert
mode, `Esc` to return to normal mode.

## As a pager

A file name of `-` reads the document from standard input. vic drains the
pipe first, then reopens `/dev/tty` for keystrokes, so the document and the
user's keys do not have to share a descriptor. The buffer that results has
no name, so `:write` must be given a path.

`-p` adds what a pager needs on top of that: it implies `-R`, and it removes
the terminal markup a formatter emits — CSI escape sequences, and the
backspace overstrike groff produces when `GROFF_NO_SGR` is set. That makes
vic usable as the man(1) pager:

```sh
export MANPAGER="vic -p -"
```

`docs/PAGER.md` covers the setup, the reason the descriptor swap is needed,
and the regression coverage.

To read a colourised document with its colours rather than without them, pipe
it in with plain `-`. The escape sequences then occupy no display column and
are passed through to the terminal, which is what `less -R` does:

```sh
git show --color=always | vic -
```

That is `:run color-escape`, and it starts on (`CFG_COLORESCAPE` in
`src/config.h`). Turn it off for a session with `:run color-escape off`, which
shows the sequences as literal text again.

`-p` is the wrong flag for that, because it strips the sequences as the
document loads and so leaves nothing to interpret.

## Features

### Editing model

- Normal, insert, replace, visual charwise, visual linewise modes.
- Count prefixes on motions and operators: `3dw`, `5j`, `"a2yy`.
- Dot-repeat (`.`) replays the last modifying command.
- Undo (`u`) and redo (`Ctrl-R`), including persistent undo across sessions
  (`:set undofile`).

### Motions

| Keys | Motion |
|------|--------|
| `h j k l` | character and line |
| `w b e W B E` | word and WORD |
| `0 ^ $` | line start / first non-blank / end |
| `gg G {n}G` | file start / end / line n |
| `f F t T ; ,` | character search within line |
| `% ( ) { }` | matching pair, sentence, paragraph |
| `H M L` | screen top / middle / bottom |
| `Ctrl-F Ctrl-B Ctrl-D Ctrl-U Ctrl-E Ctrl-Y` | scroll |

### Operators and text objects

`d` `c` `y` `x` `r` `~` `J` `>` `<` work with counts and motions.

`!{motion}` `!!` filter the addressed lines through an external shell
command, replacing them with its output (`!Gsort`, `!!tr a-z A-Z`, `3!!sort`).
Always linewise. Also works on a visual selection (`!`, prompts with
`:'<,'>!`).

Text objects: `iw` `aw` `iW` `aW`, `i"` `a"` `i'` `a'` `` i` `` `` a` ``,
`i(` `a(` `i[` `a[` `i{` `a{` `i<` `a<`, `it` `at`.

### Search

`/` `?` `n` `N` with POSIX basic regular expressions.
`*` `#` `g*` `g#` search for the word under the cursor.

### Registers and marks

Named registers `"a`–`"z` and the default register. Marks `ma`–`mz`
with `'a`–`'z` jump motions.

### Ex commands

| Command | Action |
|---------|--------|
| `:w` `:q` `:wq` `:x` | write, quit, and combinations |
| `:e file` | edit another file |
| `:rel` | re-read the current file from disk |
| `:r file` | read file into buffer |
| `:s/pat/repl/flags` | substitute |
| `:%s/pat/repl/g` | global substitute |
| `:g/pat/cmd` `:v/pat/cmd` | global and inverse-global |
| `:{range}!cmd` | filter the addressed lines through `cmd`, replacing them with its output (`:%!sort`) |
| `:set option` | toggle or assign an option |

#### `:g`/`:v` commands

`cmd` is run via the same ex dispatcher as any `:` command, so it accepts
any entry from the table above (and `:g`/`:v` themselves, nested). The
useful ones for per-line use:

| `cmd` | Effect on each matching line |
|-------|-------------------------------|
| `d` | delete the line |
| `s/pat/repl/flags` | substitute within the line |
| `y` | yank the line (overwrites the register each time) |
| `l` | list/display the line |

Others (`w`, `q`, `e`, `set`, `run`, ...) are file/session-level and just
re-run once per match rather than acting on the line.

### Options

| Option | Short | Default | Description |
|--------|-------|---------|-------------|
| `autoindent` | `ai` | off | copy indent from previous line |
| `expandtab` | `et` | off | insert spaces instead of tab |
| `ignorecase` | `ic` | off | case-insensitive search |
| `showmatch` | `sm` | off | flash matching bracket |
| `flash` | `fl` | off | flash instead of bell |
| `number` | `nu` | off | show line numbers |
| `relativenumber` | `rnu` | off | show relative line numbers |
| `tabstop` | `ts` | 8 | tab display width (see note below) |
| `cursorshape` | `cshp` | 1 | normal-mode cursor (DECSCUSR 0–6) |
| `cursorshapeinsert` | `cshpi` | 5 | insert-mode cursor (DECSCUSR 0–6) |
| `undofile` | `uf` | off | persist undo history to disk |
| `autoread` | `ar` | off | re-read the file when it changes on disk |
| `autoreadinterval` | `ari` | 10 | tenths of a second between those checks |

Cursor shape values: `0` terminal default, `1` blinking block, `2` block,
`3` blinking underline, `4` underline, `5` blinking pipe, `6` pipe.

`autoread` watches the file the buffer came from and re-reads it when it
changes, so a log being appended to can be followed. It applies only to a
read-only buffer, so `-R`, `-p`, or a file that is not writable is a
precondition. The check runs only while the editor is idle in Normal mode
with an unmodified buffer and no half-typed command, so it never
interrupts editing. The cursor and the top line keep their byte offsets,
which for an appended-to file means the same lines. A re-read discards
undo history and marks, as `:edit` does. Each check costs one `stat`;
each actual change costs a full re-read of the file. `:rel` performs the
same re-read on demand, so it needs neither `autoread` nor a read-only
buffer. It keeps the line and the column of the cursor instead of its
byte offset, clamping each into the text that arrived.

`tabstop` is re-seeded from the file type every time a file is opened, so
the default above applies only to file types that declare no width of their
own. Terraform and YAML files use 2; awk, Dockerfile, Markdown, Python,
Rust, shell and SQL files use 4; C, C++ and makefiles use 8. A `:set
tabstop=N` therefore lasts until the next file is opened.

### Syntax highlighting

Highlighting is activated automatically by file name: by the extension for
most languages, and by the base name for Dockerfiles and makefiles, which
usually carry no extension at all. The scheme is monochromatic: tokens are distinguished
by SGR attribute rather than by colour, so it reads the same on any
background.

| Token | Rendering |
|-------|-----------|
| keyword | bold |
| preprocessor | bold |
| string / character literal | grey (256-colour 245) |
| comment | dim |
| number | normal |

Languages and names:

| Language | Names |
|----------|-------|
| C | `.c` `.h` |
| C++ | `.cc` `.cpp` `.cxx` `.hh` `.hpp` `.hxx` `.inl` |
| Shell | `.sh` `.bash` `.zsh` `.ksh` |
| Markdown | `.md` `.markdown` `.mkd` `.mdwn` `.mdown` |
| SQL | `.sql` |
| Python | `.py` `.pyw` |
| Dockerfile | `Dockerfile`, `Containerfile`, either with a dotted suffix (`Dockerfile.dev`), `.dockerfile`, `.containerfile` |
| YAML | `.yaml` `.yml` |
| Terraform (HCL) | `.tf` `.tfvars` `.hcl` |
| Make | `Makefile`, `GNUmakefile`, `BSDmakefile`, any of them with a dotted suffix (`Makefile.am`), `.mk`, `.mak`, `.make`, `.inc` |
| awk | `.awk` `.gawk` |
| Rust | `.rs` |

## Design

### Philosophy

The project follows [Rob Pike's five programming rules](PRINCIPLES.md). Rule 3
and Rule 4 govern the data structure choice.  The `main` branch a piece tree,
which is a binary tree of pieces, one of the data structures Rule 4 lists, 
so that an edit costs a logarithmic number of tree steps instead of a move of
every byte after the edit point.

Behaviour is encoded as data where possible — dispatch tables, option
bitmasks, colorizer function pointers — rather than hardcoded control flow.
A small engine interprets the table; adding a new language colorizer is one
file and two lines in a registry.

### Code style

[Suckless coding style](STYLE.md): tabs for indentation, `/* */` comments,
return type on its own line, short expressive names, no typedefs for
structs, no external dependencies.

### Buffer model

```
original buffer (the file, never changed)   add buffer (typed text, append-only)
[ h e l l o \n w o r l d \n ]                [ ,   d e a r ]

pieces, in text order:  orig[0,5)  add[0,6)  orig[5,12)
text:                   "hello, dear\nworld\n"
```

`g->pt` is the piece tree (`src/pt.c`).  Its pieces are the nodes of a
treap, a binary search tree kept balanced by random priorities, and each
node stores the byte and newline counts of its subtree, so mapping an
offset to a piece, or a line number to an offset, takes logarithmic time.
No piece is longer than 4 KiB.

`dot`, `screenbegin`, `mark[]` and every other text position are `int`
byte offsets; -1 means "no position".  `src/text.c` reads the text
(`text_char`, `text_find`, `text_copy`, ...) and `src/buffer.c` changes it
(`text_insert_bytes`, `text_hole_delete`, ...).  Code that needs a
contiguous string, such as the regex engine and the colorizers, works on a
copy of one line.  The sentinel newline at offset `text_len() - 1` is
always maintained.

### Module structure

```
vic.c           command dispatch, main loop
parser.c        MONRAS normal-mode command parser
screen.c        virtual screen, diff/refresh
buffer.c        insert, delete, file I/O
pt.c            piece tree: the text storage
text.c          read access to the text by offset
undo.c          undo/redo stack
operator.c      d/c/y/x/r/~ operators
motion.c        cursor motions
range.c         operator-pending motion resolution
textobj.c       text object ranges
wordmotion.c    w/b/e/W/B/E
search.c        regex search, char-search
visual.c        visual mode
editcmd.c       insert/replace mode entry
ex.c            colon command parsing
excore.c        :set and argument expansion
line.c          line arithmetic
codepoint.c     UTF-8 navigation
scan.c          token scanning
term.c          terminal raw mode, cursor shape
status.c        status line
color.c         colorizer registry
color_c.c       C/C++ colorizer
color_sh.c      shell colorizer
color_md.c      Markdown colorizer
color_sql.c     SQL colorizer
color_py.c      Python colorizer
color_docker.c  Dockerfile colorizer
color_yaml.c    YAML colorizer
color_tf.c      Terraform (HCL) colorizer
color_make.c    makefile colorizer
color_awk.c     awk colorizer
color_rust.c    Rust colorizer
```

## Multiple files and tmux

`vic` does not implement splits or tabs. The composable alternative is
tmux: open one `vic` session per pane, let tmux handle layout.

The one thing tmux cannot provide on its own is sharing a yank buffer
between two independent `vic` processes. `vic` solves this with the `"+`
register, backed by a file at `$XDG_CACHE_HOME/vic/yank` (defaulting to
`~/.cache/vic/yank`).

```
pane 1                   pane 2
──────────────────────   ──────────────────────
+yy    yank to file      +p     put from file
+y3j   yank 4 lines
+yw    yank word
+dd    delete to file
```

`+` is the shared-register prefix. It works like a named register prefix
(`"a`, `"b`, …) but always refers to the shared file. `"+` also works for
vim-muscle-memory compatibility. The file is written on every yank and read
on every put, so any number of `vic` sessions on the same machine see the
same content. Register type (linewise, charwise, multi-line) is inferred
from the file content, so `+yy` / `+p` transfers whole lines correctly.

A suggested tmux workflow for editing two related files side by side:

```sh
tmux new-session -s work
tmux split-window -h
# pane 1: vic file_a.c
# pane 2: vic file_b.c
# Ctrl-W to switch panes; "+y / "+p to move text between them
```

## What vic does not do

- Vimscript.
- Plugins.
- Multiple windows or tabs.
- LSP or IDE integration.
- GUI.

## Testing

```sh
make check-regression-pty    # PTY-driven regression suite
make check-sanitizers-pty    # same under ASan and UBSan
```

Tests drive a real `vic` process through a pseudo-terminal, write the
result to disk with `:w`, and assert file content. The process exit code is
not the test signal — file content is.
